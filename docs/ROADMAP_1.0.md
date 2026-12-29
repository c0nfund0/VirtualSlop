<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# The road to VirtualSlop 1.0

Agreed with the owner on 2026-12-19. The detailed stages and their
acceptance tests stay in [ROADMAP.md](ROADMAP.md); this page says what each
release up to 1.0 must contain and how we know it is done.

**What 1.0 means:** a Windows user can replace VirtualBox with vslop for
everyday Windows and Linux VMs, and vslop promises that their VM files,
options and scripts keep working: from 1.0 on, an incompatible change
needs 2.0, and older files keep loading.

Every release passes the gate in [RELEASING.md](RELEASING.md): the full
`make test`, green CI, and the checks on the Windows test bench. "Run on
Windows" below always means run with WHP on a real Windows host, not under
Wine or on KVM.

## 0.2 - the manager and the VM window (2026-12-19)

What was written up to 2026-12-19: the VM manager with Settings pages,
VirtualBox and command-line import, VM format 2, `-drive`/`-nic`, VNC,
screenshots and recording, the VM window's menu bar, large RAM pages, the
process sandbox always on, the new defaults, releases and the update
check.

Done when: the release gate passes; the main window, Start/Stop and one
Windows 11 and one Ubuntu VM run from the manager on Windows.

## 0.3 - snapshots and USB devices

- Disk snapshots of a stopped VM (take, restore, delete with a crash-safe
  merge) and the manager's Snapshots page.
- Live snapshots: disk and running state together, no 4 GB RAM limit,
  extra disks and network cards allowed, Windows and desktop guests.
- Host USB devices in the guest through usbipd-win (Windows) and usbip
  (Linux), chosen in the manager. Drafted 2026-12-19: vm.cfg
  `usb-device` lines found by VID:PID and serial at each start
  (`usbipd state` / the USB/IP device list), Settings > USB devices with
  Share (usbipd bind, elevated) and Attach/Detach now; Wine and KVM only,
  never run on WHP or with usbipd-win. Webcams too (owner, 2026-12-19: a
  two-camera UVC scanner in a Linux guest): isochronous IN over USB/IP,
  run on WHP with the real cameras (docs/USB_PASSTHROUGH.md).
- A captures view in the manager (owner, 2026-12-19): the VM's
  screenshots and recordings listed with thumbnails, opened, played,
  renamed and deleted there, instead of an Explorer window on the folder.
  Written 2026-12-19 (the Captures window); run under Wine, not yet on
  Windows.

Done when: on Windows, a Windows 11 guest is snapshotted live, changed,
and restored to the exact earlier state (files and running programs); a
USB stick and a USB serial adapter work in a Windows and a Linux guest.

## 0.4 - security, networking, stable formats

- Stage S finished: a written threat model, every guest-facing device
  reviewed, every SECURITY.md finding fixed, fuzzing of every device model
  in CI (already running), the Windows sandbox tightened (AppContainer or
  low integrity, if WHP allows it).
- Networking (port forwarding left out for now: owner, 2026-12-20): a
  host-only network and an internal network between VMs (guests only: no internet, no host); an
  isolated mode with packet capture. (Internal networks drafted
  2026-12-20 as `-net internal=NAME`, without DHCP: guests use static
  addresses.)
- DNS control in the built-in NAT (owner, 2026-12-19), no drivers or admin
  rights needed:
  - `dns-log`: every name the guest asks for, with the time and the answer,
    in a log file and in `stat`;
  - `dns-hosts=FILE`: own entries as in a hosts file, with wildcards
    (`*.example.com`) and "block" (no answer);
  - `dns=sinkhole:IP`: every name answered with one fixed IP (with the
    isolated mode, the guest reaches only that);
  - redirecting connections for an IP to a local port, so that fixed IP
    can be a server on this computer.
  The file is one the owner names; its entries are bounded and checked like
  every other input (CODING 2.3), and logged names go through `term_filter()`.
  Drafted 2026-12-20 (run on Linux/KVM, not yet on Windows): all four, as
  `dns-log[=FILE]`, `dns-hosts=FILE`, `dns=sinkhole:IP` and
  `redirect=IP:PORT-HOSTPORT` per card, with the manager's DNS box; logged
  names are escaped to printable `\xHH` before they are written anywhere,
  which is stricter than `term_filter()` (docs/USAGE.md).
- From the comparison with VirtualBox, Hyper-V, QEMU and libvirt (owner,
  2026-12-19), the small and the important ones:
  - **virtio-rng**: entropy for the guest from `host_random()`, so a fresh
    guest's crypto (SSH host keys, TLS) never starts with a weak pool;
    rate-limited, the guest's requests bounded like every ring.
    Done 2026-12-20 on KVM (`-rng`, on by default; `src/dev/dev_virtio_rng.c`;
    Alpine's virtio_rng reads /dev/hwrng at the 1 MB/s limit); never run on
    WHP, viorng in a Windows guest never tried.
  - **Hyper-V enlightenments for Windows guests** (paravirtual reference
    timer, synthetic interrupt controller and timers, the hypercall page,
    as QEMU's `hv-*` options give them): first an experiment on which of
    them WHP provides itself (its synthetic processor features), then
    those that are possible; measured with a Windows 11 guest's CPU load
    at idle and its boot time. Drafted 2026-12-20: `-hyperv`
    (docs/HYPERV_ENLIGHTENMENTS.md), off by default; runs on KVM, never
    on WHP: the bench experiment there is the measurement.
  - **`vslop set NAME KEY=VALUE`**: change a VM's settings from a command
    line, as `VBoxManage modifyvm` and `Set-VM` do, through the same
    checks as the Settings pages.
    Written 2026-12-20 (feature/0.4-vmops), not yet run on Windows.
  - **Clone** a VM (full copy, or linked to a snapshot), in the manager
    and as `vslop clone`.
  - **Save state**: close a VM and continue exactly where it stopped
    later (built on the live snapshots of 0.3), a button and
    `vslop stop --save`.
  - **Disk resize**: grow a raw or `.vdi` disk while the VM is off, in the
    manager and as `vslop -resize`.
  - **Guest agent**: the guest's IP addresses in the manager, a clean
    shutdown and time sync through it. Drafted (branch
    feature/0.4-guest-agent: protocol 2, docs/GUEST_AGENT.md); run on
    Linux/KVM, not yet on Windows.
  - **The control port documented as a stable API** (part of the format
    freeze below), so scripts can rely on it as on libvirt's or
    VirtualBox's.
    Drafted 2026-12-20: docs/CONTROL_API.md (every command, its replies,
    the release that added it; `version` answers `api 1`).
  - **IPv6** in the NAT.
- The `-noapic` gap closed (PCI interrupts routed without the APIC) or the
  mode removed. Done 2026-12-20 on KVM: with the built-in BIOS and
  `-kernel` the PIRQs are routed (virtio-blk and virtio-net on XT-PIC,
  `tests/test_pirq_linux.sh`); `-noapic` with `-bios` (UEFI, which gets no
  ACPI tables without the APIC) is refused. Never run on WHP.
- Formats frozen: `vm.cfg`, snapshot files, TPM and UEFI variable state,
  the command-line options and the control-port protocol are reviewed
  once more and documented as stable; every later change must load the
  old form. Drafted 2026-12-20 (branch feature/0.4-freeze): "Stable since 0.4"
  in docs/VM_FORMAT.md (vm.cfg, snapshots.cfg, linked-clones.cfg, machine
  state files, TPM and UEFI state), docs/CONTROL_API.md and
  docs/GUEST_AGENT.md, stable and experimental options in docs/USAGE.md;
  `tests/test_compat.sh` loads what vslop 0.2 and 0.3 wrote
  (tests/compat/) on Linux/KVM; never run on WHP.

Done when: the threat model and review are published in SECURITY.md with
no open Critical or High findings; two VMs reach each other on an
internal network, on Windows; a guest's DNS queries are logged, an own
entry and a sinkhole answer are used by the guest; the format documents carry a "stable since
0.4" line and tests load files written by 0.2 and 0.3.

## 0.4.1 - bundled UEFI and Guest Tools

- Include OVMF and the Guest Tools ISO in the release archives. New VMs
  can use bundled UEFI and get their own variable stores.
- On WHP, use the bundled firmware to install Windows 11 with Secure Boot
  and boot Ubuntu. Check a second boot, offline guest tools installation,
  and an existing VM with its configured firmware and variable store.

## 0.4.2 - 3D GPU (virtio-gpu Venus rendered on the host GPU)

- `-gpu3d [on|off]` (vm.cfg `gpu3d = on`; off by default): 3D acceleration for
  `-vga virtio`. WHP offers third-party hypervisors no GPU passthrough, so
  the GPU is emulated, as VirtualBox does on WHP: the guest's Vulkan (the
  virtio-gpu Venus capset) runs on the host GPU through virglrenderer. The
  device side (capsets, contexts, 3D resources, transfers, submits, 3D
  scanout) is in this release, and the release Windows (MinGW) build links
  virglrenderer - cross-built by tools/build_mingw_virgl.sh (libepoxy +
  virglrenderer 1.3.0, pinned, hash-checked) wired into release-build.yml - so
  `-gpu3d on` renders on the host GPU there (virglrenderer loads the host's
  vulkan-1.dll itself). A build without virglrenderer (the MSVC build, and
  Linux/KVM for now) offers no 3D capset and refuses 3D commands (fail closed).
- On WHP (release MinGW build, which links virglrenderer): a Windows 11 guest
  with `-vga virtio -gpu3d on` enumerates the Venus capset through the vgpu3d
  driver; a Linux Venus guest renders on the host GPU. With the MSVC build
  (no virglrenderer), check that `-gpu3d on` boots a guest and refuses 3D
  cleanly (no capset).

## 0.5.0 - a self-contained Windows VM package

The owner approved the split into 0.5.0 through 0.8.0 on 2026-12-20.

**Owner's findings on 0.4.3 (2026-12-23), first in 0.5:**

1. **Snapshots with `-gpu3d on` while the guest uses 3D** (a GNOME
   desktop) are refused: the host GPU's state is not saved. Design first
   (docs/GPU3D_SNAPSHOTS.md): keep per context the commands that create
   lasting objects (shaders, states, samplers, surfaces, vertex
   elements), read every 3D resource's contents back through the
   renderer, and on load make the contexts and resources again, upload
   the contents and replay the kept commands; refuse (as now) whatever
   cannot be replayed. Until then the refusal says what to do and the
   manager's Snapshot button says why before it is pressed.
2. **Machine > Load snapshot offers `*.snap` files** but a VM started from
   its folder (every manager VM) keeps live snapshots as
   `Snapshots/{uuid}.state` + `.vdi` images named in snapshots.cfg. The
   menu lists those snapshots by name (as the manager's Snapshots
   window) and loads the chosen one; the file dialog stays only for
   `-snapdir` machine snapshots.
3. **Host key combinations** (follow-up to 0.4.3's `-host-key`): two keys
   held together as the host key, e.g. `-host-key ralt+rshift`, Right
   Alt + Right Shift, Left Ctrl + Left Alt; the manager's list offers the
   common pairs.
4. **The "freeze" was an unseen pause** (found by the owner 2026-12-23):
   the host key was Right Shift, so typing a capital P with the right
   Shift is Host+P and paused the VM; pressing it again resumed. The only
   sign was " - Paused" in the title bar. Fixes: (a) while paused the VM
   picture is dimmed with "Paused - HOST+P resumes" drawn over it (both
   windows, also full screen), and the manager list shows Paused (item 5);
   (b) a host key that is a typing modifier (Right/Left Shift) gets a
   warning in the manager and in `-host-key` help, and the default
   suggestion for it is a combination (item 3); (c) a pause from the
   keyboard is logged with the key that did it.
   Seen in the same session, separate and lower: a restore moved
   IA32_TSC_ADJUST on every CPU ("TSC ADJUST differs: CPU0 0 -->
   -245217820156. Restoring"); restore the TSC without moving it (WHP's
   TSC offset, not a TSC write).
5. **Pause / resume in the manager**: a toolbar button and a menu item
   (and the right-click menu) for the selected running VM, through the
   control port's `pause`/`resume`; the list shows "Paused".
6. **Devices > Insert Guest Tools CD** in the VM window: puts the bundled
   vslop-tools.iso into the CD drive of the running VM (a CD drive is
   added at start when the VM has none), with eject; the control port
   gets `cdrom insert FILE|tools` and `cdrom eject` (media change with
   the ATAPI unit-attention the guest expects).
7. **Surviving a removed disk** (2026-12-23: the drive holding the DEV
   VM's disk was pulled by accident; the VM died, the guest recovered on
   the next boot). Today a refused *write* is held and the machine pauses
   (disk_guard.h, -werror stop), but a failed *read* goes to the guest as
   an error at once, and the retry uses the same file handle, which stays
   dead after Windows removes the drive. Planned: (a) a read failing with
   a "device gone" error (ERROR_DEVICE_NOT_CONNECTED, ERROR_NOT_READY,
   ERROR_FILE_INVALID, ERROR_DEV_NOT_EXIST, ERROR_NO_SUCH_DEVICE; Linux
   EIO/ENODEV/ENXIO) is held like a write: the command stays busy and the
   machine pauses with "the drive holding DISK was removed: reconnect it
   (the machine resumes by itself)"; (b) the retry reopens the image by
   its path, and only if it is the same file (size, the VDI header's
   UUIDs, Windows' file ID where the volume keeps it) swaps the handle in;
   a different file is refused and the machine stays paused; (c) the VM
   window's pause picture says why (disk, not the host key) and the
   manager's list shows "Paused: disk removed"; (d) a test that swaps a
   disk file's handle for a failing one mid-run (Linux: a device-mapper-
   free stand-in, an fd closed under it) and checks nothing reached the
   guest as an error.


**Planned before 0.4.3 shipped:**

- Bundle the guest tools ISO in the Windows and Linux archives. Keep the
  standalone ISO and verify that the copies match. Attach it offline.
- Bundle matching OVMF CODE and VARS files. New VMs get a private variable
  store. Keep existing firmware paths, UEFI variables and TPM state.
  Verify the firmware sources, hashes and notices before shipping.
- In New VM, keep an existing disk in place by default. Offer a move into
  the VM folder when safe. Never offer it for a VirtualBox `.vbox`.
  Verify that a failed move or save leaves the original VM usable.
- Portable raw disk snapshots drafted on `feature/0.5-integration`.
  Format 2 records a whole-file hash for newly frozen raw bases and
  checks it when file times change. Format 1 remains readable. VDI-only
  trees still use format 1. Linux copy and restore passed. Pending on
  WHP: copy a powered-off VM from Linux without preserving timestamps,
  verify the disk contents and restore a disk-only snapshot.
- The guest's clock after a pause, a host sleep or a snapshot load
  (owner, 2026-12-23: the DEV guest showed 00:59 at 10:02, after the host
  slept overnight). The guest's system clock stops while the VM does not
  run and Linux never re-reads the RTC (which was right: 08:02 UTC).
  vslop already notices and sends the host's time through the agent
  (docs/GUEST_AGENT.md "Clock"), but a Linux agent installed the default
  way runs as the desktop user without CAP_SYS_TIME, so it is answered
  "not allowed" (setcap is an opt-in nothing does), and the guest had no
  NTP running either. To do: the clock set out of the box - on Linux a
  small root service for TIME_SET only (as the Windows service below;
  not setcap on a user-writable binary), installed by `install.sh`; the
  manager and `agent` saying plainly when the guest's clock could not be
  set; a test that pauses a guest for minutes and checks its clock after
  resume. Also found then: (1) vslop sends the time only on an event
  (resume, stalled polls, a host clock jump), not when an agent
  connects, so an agent started or given the right later never fixes a
  clock already behind - send it on HELLO too; (2) the RTC's IRQ 8 never
  reached the DEV guest on WHP (`/proc/interrupts`: rtc0 0 on every CPU),
  so `hwclock --hctosys` timed out waiting for the update interrupt
  (`--directisa`, polling the UIP bit, is the workaround) - find why
  cmos.c's UIE/alarm interrupt is lost on the I/O APIC path, with a
  Linux guest test (`hwclock`, an RTC wakealarm).
  The Linux agent's split (owner, 2026-12-23: "should the agent be
  system service"): a root systemd service for the clock and shutdown,
  the per-user agent for clipboard and files (they belong to the
  desktop session), talking over a local socket only the user's session
  may use - the same split as the Windows service.
  Done (feature/0.5-clock): TIME_SET at HELLO and when the Windows host
  says it woke (`WM_POWERBROADCAST`), the clock-jump check against
  `QueryUnbiasedInterruptTime`; IRQ 8 found - cmos.c's alarm rang only
  with every field "don't care", and Linux runs /dev/rtc's update
  interrupts on an exact alarm (`tests/test_rtc.sh`,
  `tests/test_rtc_linux.sh`); the Linux clock service
  (`vslop-agent --clock-service`, docs/GUEST_AGENT.md "Clock service
  (Linux)"): RTC against the guest's monotonic clock, plus the desktop
  agent's requests near the RTC's time, so no relay was needed. Open:
  WHP runs (host sleep, `hwclock --hctosys` on DEV), the manager saying
  when the clock could not be set, a pause of minutes on WHP.
- The Windows guest agent as a service (found while building 0.4): the
  part that sets the clock (and shuts down) runs as a small SYSTEM
  service, the desktop part (clipboard, files) talks to it over a local
  pipe, so time sync also works when the desktop user is an
  administrator (UAC strips SeSystemtimePrivilege from their everyday
  token; 0.4's install.ps1 grant helps standard users only).

On a clean Windows host, unpack the release and use the manager to install
Windows 11 from the user's ISO with Secure Boot and TPM, without downloading
extra firmware or using the command line. Boot Ubuntu too. Verify a second
boot, guest tools installation, clock sync, shutdown, disk moves, snapshot
restore and upgrades of existing VMs on WHP.

## 0.6.0 - storage, networking and VM management

- Add an NVMe controller and test the Windows inbox driver.
- Add bandwidth limits per network card.
- Bridged networking (owner, 2026-12-19): the VM as a machine of its own
  on the host's LAN, with its own MAC and DHCP address. Research first,
  then one backend: on Windows Hyper-V's virtual switch through the Host
  Compute Network (HCN) API is the first candidate (it fits WHP and needs
  no third-party driver); Npcap or a TAP adapter only if HCN cannot do it;
  on Linux a TAP device on a bridge. Built: HCN cannot carry a WHP VM's
  frames (docs/BRIDGED_NET.md), so Windows uses a TAP-Windows adapter.
- Add disks to running VMs (from 0.7.0, owner 2026-12-23): a second
  disk attached to a running VM through the manager, the VM window and
  the control port, kept in vm.cfg.
- Groups and tags in the manager (from 0.7.0).
- The vslop.exe command line of a manager VM (owner, 2026-12-23): the
  manager shows the exact command it starts the selected VM with, ready to
  copy (a context-menu item and in the details pane), so a VM can be run
  or scripted by hand. Its secrets stay out: the control token and other
  credentials are not shown (vm.cfg keeps them).
- Left over from 0.5 (owner's test of 0.5.1, 2026-12-23): Win+P with
  `-host-key win` still does not pause (the Windows key is otherwise
  taken); the 3D snapshot record and replay (docs/GPU3D_SNAPSHOTS.md);
  a restore moving IA32_TSC_ADJUST; the manager saying when the guest's
  clock could not be set; `tests/test_agent_linux.sh`'s flaky "in the
  middle of a message" snapshot refusal.

On WHP, boot from NVMe, check disk contents after a restart, obtain a
separate LAN address in bridged mode and measure limits on two cards
independently. Recheck existing NAT and isolated configurations. Hot-add
a disk and check its contents after a restart, reopen the library to
check groups and tags, and run a VM from the command line the manager
shows.

## 0.6.4 - guest CPUs keep their cores (released 2026-12-27)

The owner's lost-time monitor (vslbench64-monitor.iso, AMD 7800X3D,
2026-12-26): with vslop at normal priority, opening a browser and running
a speed test on the host took 10-27% of every guest CPU's time, with
stalls up to 19 ms; the same steps with `start /high` left no trace
(1.0% on average, worst second 1.6%, longest stall 1.3 ms). Windows gave
the guest CPUs' cores to the host's other normal-priority threads.

- The guest CPU threads run at a raised priority by default; the
  window, 3D renderer and other helper threads stay normal, so vslop's
  own bulk work (drawing, 3D, disk copies) never pushes the host aside.
  Measured with the monitor and a browser speed test on the host
  (2026-12-26, longest stall): normal 18.8 ms, above normal 14.9 ms,
  highest 10.4 ms, Windows' multimedia class (MMCSS) about 2 ms (it
  takes the CPU away for 2 ms in every 10 ms), time critical 1.1 ms with
  1.2% of the time lost. Time critical is the default when the host has
  cores to spare; with all 4 guest CPUs busy the host stayed usable.
  A halted guest CPU uses nothing, so only a busy guest can take time
  from the host.
- On a host with few cores (a 4-core laptop with `-smp 4`) the default
  stays lower when the guest has about as many CPUs as the host; the
  exact rule is settled with a monitor run on such a laptop.
- Options: `-priority auto|normal|above|highest|critical|mmcss|high`
  and a CPU limit like VirtualBox's execution cap, `-cpu-limit PERCENT`
  (the job object vslop already runs in caps the process's CPU time),
  for VMs meant to run in the background; vm.cfg and vslop-manager's
  Settings > System. A cap makes a busy guest pause when its share is
  used up, so it is off by default and the help says so.
- A paused machine's CPU threads wait for a signal instead of looking
  every 2 ms, so a paused VM leaves the host's cores idle.
- The lost-time monitor ISO is built by `make bench64`, and vslbench64's
  lost-time rows run three times and report the median and the worst, so
  one unlucky run does not decide them.

## 0.6.5 - snapshots on Windows, faster UEFI start (released 2026-12-28)

- The UEFI variable store is mapped into the guest as read-only memory
  while the flash chip is in read-array mode (QEMU's "ROMD" mode), so
  OVMF's scans of it no longer exit; writes and flash commands still go
  to the chip. The owner's Ubuntu guest spent 2.0 s and 526,846 exits
  before OVMF's first console line (`VSLOP_DEBUG=boot`, WHP, 2026-12-27);
  on KVM the bundled OVMF went from 3.3 s and 418,433 exits to 0.8 s and
  about 92,000 (branch feature/pflash-romd). Check on WHP: the exits and
  time to the first console line, `efibootmgr` changes kept across a
  restart, Windows 11 with Secure Boot, a snapshot from the manager.
- Snapshots on Windows (owner's tests 22-24, 2026-12-27): the guest's
  TSC after a snapshot load (each CPU's TSC set again just before it
  next runs), the TPM's permanent state in machine snapshots (a load
  rolls the TPM back with the machine), Hyper-V save state and resume
  (IA32_XSS restored: without it Windows stopped with 0x3B in
  nt!SwapContext's xrstors), a live snapshot of a Windows guest with
  `-hyperv`. Moved here from 0.7.0 (2026-12-27), with the DPAPI option
  for the TPM's state:
- Snapshots with Hyper-V enlightenments on (`-hyperv`; owner,
  2026-12-26). Today refused (snap_hyperv_refused()): the hypervisor holds
  the state. WHP can read and set all of it: the synthetic registers
  (SynIC 0x4000-0x4013, hypercall, guest OS id, VP assist, reference TSC),
  the partition's reference time, and per CPU the SynIC message and event
  pages and the synthetic timers as one block
  (WHvGet/SetVirtualProcessorState). Restore order: reference time before
  the timers, the timers last. Snapshot format 6, written only with
  `-hyperv`, so other snapshots still load in older versions. Check with
  a Windows 11 guest: save and load at the desktop, across a cold start,
  and under load. Drafted 2026-12-27 (branch feature/hyperv-snapshots):
  runs on KVM (Linux guest on the Hyper-V clock and timers, live and
  across a cold start); the WHP side never run (docs/HYPERV_ENLIGHTENMENTS.md
  "Snapshots", bench step 5).
- Snapshots with nested virtualization while a hypervisor runs in the
  guest (`-nested`; owner, 2026-12-27). **Done on KVM, WHP written
  (2026-12-27, branch `feature/nested-snapshots`):** snapshot format 7
  (each CPU's nested MSRs and the platform's nested-state block);
  KVM_GET/SET_NESTED_STATE with a trial on each CPU before anything
  changes; WHvGet/SetVirtualProcessorState's
  WHvVirtualProcessorStateTypeNestedState (0x1002, 8 KB) on WHP, never
  run there yet; `tests/test_nested_snap_linux.sh` (SVM idle and a
  nested guest running, each loaded into a fresh vslop). Before, a snapshot was refused while
  a guest CPU has AMD-V or VT-x on (EFER.SVME, CR4.VMXE;
  snap_virt_refused()), which happens whenever the guest runs a VM of its
  own: KVM, VirtualBox, WSL2 or Hyper-V in a Windows guest. That state is
  the hypervisor's: on AMD the host save area (VM_HSAVE_PA) and, with a
  nested VM running, its VMCB; on Intel the VMXON state and the current
  VMCS. KVM hosts save and restore it with KVM_GET/SET_NESTED_STATE, as
  QEMU does. WHP: find out whether WHvGet/SetVirtualProcessorState has a
  nested-state type on current Windows 11; if not, at least AMD with
  SVM on but no nested VM running (only EFER.SVME and VM_HSAVE_PA to
  carry), the case of a Linux guest with kvm_amd loaded and idle. Check
  with a Linux guest running a KVM VM: save and load while it runs, and
  with kvm_amd loaded but idle.
- The TPM's state encrypted for the Windows user with DPAPI, optional
  (owner, 2026-12-26): a copied VM folder then cannot use the TPM's keys
  (BitLocker, Windows Hello) on another account or computer; off by
  default, because the VM then no longer moves between users. Drafted
  (feature/tpm-dpapi): `-tpm-protect user`, vm.cfg `tpm-protect`, the
  manager's Security box; tested with Wine's DPAPI, not yet on Windows.
- Disk and TPM fixes: AHCI flushes on the worker thread with the device
  lock let go, the TPM's state file written off the vCPU (a Windows
  login no longer waits for it), virtio doorbells on WHP (off by
  default there: disk reads 9.5 us, 104k IOPS with them off), the
  virtio-gpu scanout fix and the 3D query fix (virglrenderer's queries
  checked after the guest's work, so GNOME's compositor no longer waits
  for ever).

## 0.7.0 - appliances, desktop integration, 3D for Windows guests (owner agreed the list 2026-12-27, widened 2026-12-28)
- Import OVA/OVF appliances (the rest of 0.7.0 moved to 0.6.0 by the
  owner, 2026-12-23).
- Export a VM as an OVA/OVF appliance (owner, 2026-12-25), the
  counterpart of the import: the disks as streamOptimized VMDK, the
  settings (CPUs, memory, firmware, controllers, NICs) as OVF, so
  VirtualBox and VMware can import it. The manager's export dialog also
  shows, for the VM's own disks, the commands that convert them by hand
  for QEMU, VirtualBox and VMware (`qemu-img convert`, `VBoxManage
  clonemedium`), and says what does not travel (the TPM state - suspend
  BitLocker first - and memory snapshots).
- Combine a disk's snapshots into one image in the manager (owner,
  2026-12-25): merge the chain of differencing VDIs into a single disk,
  either for export or to drop the history, with the snapshots it removes
  listed before anything is written; with a progress bar showing how much
  of the source layers has been read (MB and %), the same for deleting
  one snapshot - today the manager shows only a busy bar (owner,
  2026-12-27).
- With `-gpu3d on`, Firefox's GPU renderer (WebRender) draws no text
  (known since 0.4.3; still there in the owner's test of 0.6.0). Cause
  found and fixed 2026-12-24 (branch fix/gpu3d-firefox-text,
  tools/patch_virgl.py), shipped in 0.6.1. **Done:** the owner saw
  Firefox draw its text with `-gpu3d on` on Windows (2026-12-27).
- Moved to 0.6.5 (2026-12-27): snapshots with Hyper-V enlightenments on,
  snapshots with nested virtualization, the TPM's state encrypted with
  DPAPI.
- Disk tests in vslbench64, the low-level layer (owner, 2026-12-26): the
  benchmark OS drives an AHCI, NVMe and virtio-blk disk itself, as it
  drives the network cards, so every VM is measured through the same
  driver and the difference is the VM's own disk path. Rows: 4 KB random
  read at queue depth 1 (what starting programs and opening files wait
  on), 4 KB write followed by a flush (databases, package installs: shows
  whether the write really reached the disk), sequential read and write
  in MB/s, and the exits and microseconds one request costs.
  vslbench-host times the host's own disk the same way as the baseline.
  It writes only to an empty test disk carrying a marker vslbench-host
  wrote, refuses any other disk, and fills the test area once before
  measuring (a growing .vdi or .vmdk is slower on its first write to an
  area). The comparison page shows each VM's host cache setting: VMware
  and VirtualBox cache in host memory by default, which measures RAM
  rather than the disk, so where a VM allows it the rows are measured
  with that cache off too. A guest's own file system and cache are not in
  these rows: they show the VM's overhead, not how fast a guest OS
  installs.
- If time allows (owner, 2026-12-27): a finer boot trace (the 1.5 s
  between GRUB starting and ExitBootServices split into GRUB, the kernel
  and initrd load and the kernel's EFI stub); faster receive of many
  small packets in the NAT (UDP receive 326 Mbit/s against 691 sent);
  a halted CPU woken sooner on AMD (`hlt_wake` 113 us, VMware 53 us).
- Moved out (owner, 2026-12-27): running a command in the guest through
  the agent stays deferred; the Q35/PCIe study is done
  (docs/Q35_STUDY.md).
On WHP, boot an imported appliance and check its disks and settings.

- Added by the owner (2026-12-28):
  - 3D for Windows guests, brought forward from "Not in 1.0". First a
    study (docs/WIN3D_STUDY.md) of the guest drivers and their signing,
    then the path it recommends; if a full driver is not ready, an
    experimental first step.
  - Several monitors (virtio-gpu's extra scanouts, one window or one
    tab per monitor).
  - A microphone: an HDA input, off by default, enabled per VM and
    shown in the Devices menu; the host's capture device opened only
    while the guest records.
  - Drag and drop of files between the host and the guest, and a
    seamless mode (the guest's windows shown on the host's desktop),
    through the guest agent.
  - A remote display (RDP), only if it turns out simple; otherwise it
    stays after 1.0.
  - Fixes found while testing 0.6.5: an empty CD drive in every VM with
    Devices > "Insert disc..." (an ISO chosen while the VM runs);
    AltGr characters (`| { } [ ] @`) reaching the guest; the disk
    lock rework (no mouse and keyboard stutter during heavy disk
    writes on virtio-blk, NVMe and AHCI); removing a disk that has
    snapshots (merge them, or keep them set aside); the virtio-net
    doorbell stall in the NAT; `vslop set` refusing a UUID change with
    `-tpm-protect user`.

## 1.0.0 - signing, installation, compatibility and stability

The owner folded 0.8.0 into 1.0.0 (2026-12-28): after 0.7.0 no new
features, only what makes vslop trustworthy. That means signed programs,
an installer, every feature run on Windows, and release candidates with
soak tests.

### Windows installation, signing and compatibility (was 0.8.0)

- Every user-facing feature run on Windows: the manager's dialogs and
  imports, background VMs and the Windows service, the close dialog and
  tray icon, sound, recording (MP4), VNC, extra disks and cards, the
  virtio drivers in a Windows guest (viostor, NetKVM, vioinput,
  viogpudo), the guest agent's installer and host-to-guest clipboard.
- Intel hosts as well as AMD, including nested virtualization.
- The guest list below passes on Windows, automatically: the self-hosted
  runner on the owner's machine (`whp-bench.yml`) runs it for every
  release candidate.
- Signed Windows programs (Authenticode; SignPath's open-source programme,
  Certum's open-source certificate, or another option decided then).
- An installer: MSI, or a zip with Start-menu entries and an uninstaller.
  Question for the owner (from 0.4's USB menu, 2026-12-20): bundle
  usbipd-win in it? usbipd-win is GPL-3.0 (its COPYING.md; source files
  GPL-3.0-only), which vslop's GPL-3.0-or-later can carry: shipping its
  MSI unchanged next to ours, with its licence and a pointer to its
  source, is allowed. Today vslop offers "Install usbipd-win" (winget)
  and the download page instead; bundling would save the user that step
  but makes vslop's installer install a kernel driver and pins its
  usbipd-win version to our releases.
- A finished user guide with troubleshooting.
- Honest performance figures against VirtualBox and Hyper-V, with the
  method published; the decompression gap measured and explained.
  First (owner, 2026-12-19, started after 0.2): benchmark scripts run
  inside Ubuntu and Windows 11 guests, the same guest in each VM: disk
  (`fio`, `diskspd`), network (`iperf3`), boot time, a compile, copying to a
  shared folder; results kept in `bench/` with the hosts and versions.
- After them: a 64-bit `vslbench` (long mode with paging, several CPUs)
  next to today's real-mode one, timing single mechanisms - an MMIO exit,
  an APIC interrupt round trip, page faults and TLB misses, IPIs - to
  explain and fix what the guest scripts show as slow. **Built
  (2026-12-24):** vslbench64 (`make bench64`, bench/README.md
  "vslbench64"), with `vslbench-host` and `bench/compare64.py`; ran under
  vslop (built-in BIOS and OVMF) and QEMU on KVM. Still to do: runs on
  WHP, VirtualBox, Hyper-V and real hardware, and the results published
  here; shipping it in the release zips is the owner's call (not for now).

Guest list: Windows 11 (install from ISO, Secure Boot, TPM), Windows 10,
Ubuntu, Fedora, Debian, Alpine, FreeDOS.

Verify the signed installer or packaged programs on a fresh Windows host,
including upgrade and uninstall. Complete the WHP coverage in AGENTS.md
for all shipped features. Run the guest list on AMD and Intel hosts and
publish the benchmark method and results.

### Windows 3D (GPU-P): one guest at a time (owner, 2026-12-29)

Until the GPU is separated per guest process (after 1.0, below), 1.0
limits GPU partitioning instead: while a VM with GPU-P runs, vslop and
the manager refuse to start another VM, with a message that names the
running GPU-P VM. Starting a GPU-P VM while other VMs run is refused the
same way. (Whether VMs without GPU-P may run beside it is the owner's
call when this is built.)

### Release candidates and production stability

- Release candidates (`v1.0.0-rcN`, pre-releases) for anyone on the
  "Release candidates" update channel.
- Soak tests: VMs running for several days without a crash or leak; disk
  safety under power loss and a full drive; no known bug that can lose
  data.
- Nothing new: only fixes between the first candidate and 1.0.

Done when: a candidate has been out for at least two weeks with no open
data-loss, crash or security bug, and the soak tests pass on the bench.

## Linux release (on hold, owner 2026-12-19)

Until then a release carries only the plain `linux-x86_64` tarball.

- A Linux manager with the same look and feel as vslop-manager.exe: the
  same window, toolbar, details pane, Settings pages and dialogs, on the
  same VM folders and `vm.cfg`.
- Packages built on GitHub with the release: `.deb` (Ubuntu 24.04+,
  Debian 13), then `.rpm` (Fedora), each installed and started in CI.

Done when: the Linux manager passes the same checks as the Windows one,
and both packages install, start a VM and uninstall cleanly in CI.

## Backlog (found while building 0.4)

- ~~Snapshots with shared folders enabled~~: done in 0.4.3 (live
  snapshots save the virtio-fs node and handle tables; a file held open
  after it was deleted is still refused).
- `vslop -resize` of a dynamic VDI with every block allocated is
  refused (its block map cannot grow in place); a resize that writes a
  new VDI would lift that (owner 2026-12-20: accepted for 0.4).

## 1.1.0 - isolated analysis sessions (owner approved 2026-12-20)

After the 1.0 stability work, add one Manager preset for a disposable
session (docs/ROADMAP.md, Stage S). Start with networking off. Optionally
allow one isolated card with local DNS logging and packet capture. Refuse
redirects, extra cards, host USB devices, shared folders and guest agent
integration, including clipboard and file transfers.

Use a private working copy of the disk, TPM and UEFI state. Never start
the original VM if creating the copy fails. Keep logs outside the copy.
Defer simulated services, automated reports and multi-VM orchestration.

Acceptance on WHP with a benign guest: verify the restrictions, change
a test file and restart the session from the unchanged baseline. Repeat
after an interrupted run. Verify that only the requested logs and
captures persist. Require independent containment review before
recommending the preset for untrusted workloads.

## After 1.0 (from the comparison, owner 2026-12-19)

Wanted, but not needed to replace VirtualBox for everyday VMs: port
forwarding into the guest (left out of 0.4 by the owner, 2026-12-20; a
forward off 127.0.0.1 would be a listener without a token, AGENTS.md
security rule 5, to be decided with it); a remote display that carries
sound, USB and the clipboard (RDP or SPICE), unless 0.7.0 finds RDP
simple (several monitors, a microphone, drag and drop and a seamless mode
moved to 0.7.0 by the owner, 2026-12-28); PXE network boot; disk encryption (and the TPM state file encrypted);
network filters per VM; PCI and GPU passthrough (to be researched: what
WHP allows); a chosen CPU layout for the guest, like QEMU's
`-smp 8,sockets=1,cores=4,threads=2` (owner, 2026-12-26: on request;
`-smp N` stays one package of N cores, which Windows Home needs), for
guests that should see hyper-threading and for multi-socket or NUMA
testing.

### Windows 3D (GPU-P): the GPU separated per guest (owner, 2026-12-29: after 1.0)

0.7.0's GPU partitioning (branch feature/gpup-vmbus) runs every guest
GPU object - devices, contexts, allocations, submitted command buffers -
inside the vslop process, on one host GPU address space. That was the
owner's choice to reach a first 3D picture sooner ("single process
first"), and it is a known limit until this is done (to be said in
the 0.7.0 and 1.0 notes for GPU-P):
- one guest process can reach another guest process's GPU memory;
- guest GPU commands run with access to whatever vslop itself has on
  that GPU.

After 1.0 the guest's GPU work moves out of vslop, as Hyper-V does:
- a host helper process per guest process (a separate GPU address space
  for each), started and stopped with the guest process
  (CREATEPROCESS / DESTROYPROCESS on the vGPU channel); at the least one
  helper per VM that keeps nothing else on the GPU;
- the helper runs in user mode with the same sandbox as vslop (job
  object, mitigations, no files) and talks to vslop over a pipe; no host
  kernel driver;
- vslop keeps the object table, the checks of every guest value and the
  mapping of pages into the guest; the helper only makes the D3DKMT
  calls;
- a helper that crashes or hangs (a guest GPU hang, a host driver error)
  takes down only that guest process's GPU objects, never vslop.

Run on WHP: two guest D3D programs at once, each seeing only its own
allocations; a guest GPU hang recovers without stopping the VM.

## Not in 1.0

Said openly so nobody waits for them: macOS
hosts, live migration between hosts, and disk formats other than raw
images and VirtualBox `.vdi` (qcow2, vhdx).
