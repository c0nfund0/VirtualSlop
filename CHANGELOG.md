# Changelog

All notable changes to VirtualSlop (`vslop`, `vslop-manager`, `vslop-agent`)
are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and version numbers
follow [Semantic Versioning](https://semver.org/spec/v2.0.0.html). Since 0.4
the file formats (vm.cfg, snapshots, TPM and UEFI state), the stable
command-line options and the control port are frozen: later versions load
what older ones wrote (docs/VM_FORMAT.md, docs/CONTROL_API.md). Before 1.0,
guest-visible hardware and the experimental options may still change
between minor versions.

Each change adds a line under **Unreleased** (docs/CODING.md 9). A release
moves those lines under a new version heading (docs/RELEASING.md).

## [Unreleased]

### Added
- Ubuntu guests show the VirtualSlop logo in the boot splash: the guest
  tools' `install.sh` sets it up (from the next boot). A splash theme you
  chose yourself stays; `--no-logo` skips it, `--remove-logo` undoes it. The
  picture the firmware draws before GRUB under the HCS engine stays. Needs
  the guest tools disc of this version.
- HCS: sound and the microphone for Windows guests (`-audio`, `-mic`,
  Settings > Sound, Devices > Microphone, the control port's `mic`). The
  guest tools install a virtual sound card (App Sandbox Virtual Audio,
  MIT, signed through Microsoft's hardware program); the guest's sound
  goes to the host over a Hyper-V socket of its own, about 60 ms late by
  design, without growing. The microphone is off by default and open only
  while the switch is on and a guest program records. Needs the guest
  tools disc of this version; older ones just have no sound.
  See docs/HCS_ENGINE.md "Sound and microphone".
- A VM manager for Linux desktops: `vslop-manager`, a native GTK 3 program
  with the Windows manager's window, toolbar, details pane, dialogs and
  words, on the same VM folders and `vm.cfg` (`make build/vslop-manager`,
  needs `libgtk-3-dev`; docs/USAGE.md "The VM manager (Linux)"). It makes,
  starts, stops, configures, clones, imports (OVA, OVF), exports and
  deletes VMs, with the snapshot tree and the CPU and memory sliders of a
  running VM. Not yet: the USB page, the update check, importing a
  VirtualBox VM or a command line, packages.
- `vslop -resize` also makes VHD and VHDX disks larger, dynamic and fixed
  (a VHD to 2040 GB, the format's limit), whole at every step if vslop or
  the host stops midway (docs/USAGE.md "Disk space"). Refused as for a
  VDI: snapshots, linked clones, a snapshot's own image, a disk in use;
  now also a disk whose `snapshots.cfg` or `linked-clones.cfg` cannot be
  read. A dynamic VHD whose file ends in a sector of zeros (a power
  failure while it grew) opens with the footer's copy at its start.
- The HCS engine has a network: a VM with a network card gets one
  adapter on Hyper-V's Default Switch (NAT), through an HCN endpoint
  vslop makes for the run and deletes after it (a crashed run's at the
  next start). The MAC is the card's `mac=`, else `hcs-mac` in vm.cfg
  (vslop-manager writes one at the first HCS start), else one made from
  the disk's path. No Default Switch, or HCN refusing: the VM starts
  without a network, said once. A card that keeps the guest in
  (`restrict=`, `nohost`, an internal network, a bridge, `dns=`,
  `dns-hosts=`, `-profile secure`) gets no adapter under HCS (fail
  closed, said in console.log); a VM without a card says so too. Port
  forwards, capture and rates are ignored under HCS with a note. A VM
  that starts without a network says why in a message box too (most
  often: no Default Switch, which comes only with the full Hyper-V
  feature, not with the Virtual Machine Platform alone).
- HCS: no Default Switch (the Virtual Machine Platform alone): vslop
  makes its own network "VirtualSlop" (Windows' ICS NAT, as WSL's, with
  HNS's DHCP server, which WSL's lacks; non-persistent; its subnet checked against the host's networks and made
  again on a clash), shared by the HCS VMs and removed by the last one; a
  crashed run's is joined. By hand: `hnsdiag delete networks
  5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90`, or a restart. A blocked card
  still gets no network; if it cannot be made, the VM starts without one,
  said. console.log gives the address, gateway and DNS HNS gave the VM,
  and the guest agent's Hyper-V socket (listening, connected, ended and
  why); the agent spells out WSAEACCES, WSAECONNREFUSED and WSAETIMEDOUT.
- HCS: Pause and Resume from the manager and the control port (`pause`,
  `resume`, idempotent; `stat` starts "paused P"), the same call as the
  window's Machine > Pause; the window shows the paused picture (shaded,
  the mark, how to resume; a click on the mark resumes) in both views; a
  paused fast view is not taken as lost. Shut down resumes a paused VM
  first. The manager greys View, Screenshot and Attach/Detach disk for an
  HCS VM with the reason, instead of failing after the click.
- HCS: the guest tools disc (`-guest-tools`) and `-cdrom` are attached
  as read-only ISOs on SCSI; the VM gets read access to that file only
  (its own SID, taken back at the end). The way to update an older guest
  agent in a guest with no network. The window's title says "guest
  tools not connected", Send files explains why (an agent older than
  0.7.0 has no Hyper-V socket) and how to update it; the manager's
  details show the guest tools' state. install.ps1 no longer says "no
  agent port" in an HCS guest.
- An elevated start's console.log: vslop writes its first line at once;
  if it cannot write the file, its messages go to
  `%LOCALAPPDATA%\VirtualSlop\FOLDER-console.log` and a message box
  says so. The manager says when console.log holds only its own line
  after an elevated run, and where to look. vslop no longer frees its console (it hides it), binds
  streams without a descriptor again, proves stderr reaches the file and
  else writes its messages to the file directly.
- vslop-manager: changing a VM's engine checks its disks, read-only, for
  a Windows volume that uses BitLocker (MBR or GPT, VDI, VHD, VHDX, raw;
  bounded; never a disk in use) and asks first: each engine has its own
  TPM, so Windows will probably ask for the recovery key; where to find
  it; "No" stays. A disk that cannot be checked is said so. The engines'
  TPM states are never touched by a switch. vslop.exe notes at the start
  when the VM last ran on the other engine.
- HCS: a refused switch-off is logged, tried again and said by `stat`
  and the manager; each cleaning-up step after the VM ends is logged,
  the network's is bounded (30 s), and the manager shows "off, cleaning
  up" meanwhile.
- vslop-manager starts an HCS VM through one administrator prompt while
  the user is not in "Hyper-V Administrators", after explaining once per
  run how to join the group ("Don't show this again" kept in the
  manager's settings); vslop never changes groups itself. An elevated
  vslop.exe removes every privilege but SeChangeNotify from its token
  before the guest-facing services start.
- The HCS engine (vslop.exe): `engine = hcs` in vm.cfg (or `-engine hcs`)
  runs a Windows guest under Hyper-V's Host Compute Service instead of
  vslop's own machine, and `gpu = partition` (`-gpu partition`) gives it a
  partition of the host's GPUs, used by the vendor's own driver in the
  guest. The VM's screen is shown in vslop's window (Hyper-V's basic
  session; keyboard, mouse, scaling, reconnect after a guest restart);
  closing it asks whether to shut the guest down or switch it off. The
  VM's disk image is converted once into a VHD in its folder, which is
  the VM's disk from then on. The control port takes `stat`, `shutdown
  [SEC]` and `poweroff`. Needs Windows 11 with Hyper-V or the Virtual
  Machine Platform, an elevated vslop, and for the window the VM worker's
  certificate, which `vslop -hcs-cert check|create|remove` checks, adds
  and removes (never added without that command). Snapshots, linked
  clones, shared folders, USB devices, sound and vslop's own devices are
  refused in this mode, each with the reason; the Linux build refuses
  both options (docs/HCS_ENGINE.md).
- The HCS engine's window has two views: the boot view (Hyper-V's basic
  session) from the firmware on, and the fast view, the guest's desktop
  (with a GPU partition, its own picture at the guest's refresh rate) from
  the guest tools' new VSlopScreen service and Virtual Display Driver
  over a Hyper-V socket, presented with Direct3D 11. It switches once to
  the fast view and back only when the guest's capture is gone or by
  hand. The window has vslop's menus and host key, greyed from one
  capability table both engines share (docs/ENGINES.md). Linux guests
  (`-guest-os linux` or vm.cfg's os): Secure Boot with the UEFI CA keys,
  the guest state file `<disk>.vmgs` (`-guest-state`), and a per-VM
  module signing key written into MokList so the guest's dxgkrnl module
  loads (guest tools `install.sh --gpup`). The key is made in the host's
  TPM when there is one and never goes to the guest: DKMS in the guest
  signs through vslop (`vslop-sign-file`, a Hyper-V socket on port
  50127), byte for byte what the kernel's sign-file makes. Windows guests get a vTPM by
  default (`-tpm none` turns it off; `-tpm on` gives Linux guests one);
  on a FAT/exFAT volume its guest state is kept sealed by the host's TPM
  and decrypted into a private folder only while the VM runs.
  Only `-gpu partition` needs administrator rights now; otherwise a member
  of Hyper-V Administrators runs it.
- Import of OVA/OVF appliances, as VirtualBox, VMware Workstation and OVF
  Tool export them: `vslop import FILE.ova|FILE.ovf [--name NAME]
  [--dry-run]`, and in vslop-manager Import > Appliance (OVA/OVF)...,
  which shows what the appliance holds and the VM it becomes before
  anything is made, with a progress bar and Cancel. Name, memory, CPUs,
  UEFI or BIOS (UEFI with the firmware that comes with vslop, written as
  `bundled:`), Secure Boot, TPM, disks with their controllers (IDE, SATA,
  NVMe; SCSI goes on SATA), CD images, network cards, USB and sound are
  taken over; what is not is listed. Disks are converted into VDI files
  in the new VM's folder from streamOptimized and monolithicSparse VMDK,
  VMDK with extent files, VHD, VDI and raw images, also gzip-compressed
  or in pieces; empty areas are skipped, so a mostly empty large disk
  imports quickly. The manifest's SHA-1/SHA-256/SHA-512 digests are
  checked for every file before anything is written. The appliance is
  treated as untrusted: links, folders and paths in the tar or the
  descriptor, XML entities, and sizes past their bounds are refused, and
  a failed or cancelled import leaves nothing behind (docs/USAGE.md
  "Importing an appliance").
- Export of a VM as an OVA appliance for VirtualBox, VMware and other
  OVF importers: `vslop export NAME FILE.ova [--force] [--dry-run]`, and
  in vslop-manager a powered-off VM's Export as appliance (OVA)..., with
  a summary first, a progress bar and Cancel. The disks go as
  streamOptimized VMDK (compressed, empty areas left out) in their current
  state, also under snapshots; the descriptor (OVF 1.0) holds the name,
  operating system, CPUs, memory, UEFI and Secure Boot, the disk
  controllers (IDE, SATA, NVMe), CD drives, NAT cards, USB and sound; a
  SHA-256 manifest is added. The summary says what does not travel (the
  TPM's state: suspend BitLocker first; snapshots and a saved state) and
  gives, for the VM's own disks, the commands that convert them by hand
  for QEMU, VirtualBox and VMware. A running VM is refused, an existing
  file is replaced only with `--force`, and a failed or cancelled export
  leaves no partial file (docs/USAGE.md "Exporting an appliance").
- vslbench64 disk tests: the benchmark OS drives an AHCI, NVMe or
  virtio-blk disk with its own drivers, so every VM is measured through
  the same guest driver. Rows: a 4 KB random read at queue depth 1 (time
  and reads per second), a 4 KB write followed by a flush, sequential read
  and write with 1 MB requests, and one controller doorbell. They run only
  on an empty test disk made by `vslbench-host -make-disk FILE SIZE`
  (a raw `.img`, a `.vdi` or a `.vmdk`), which carries a marker; every
  other disk is left alone. `vslbench-host -disk-bench FILE` times the
  host's own disk the same way, with or without the host's file cache.
  The comparison page has a Disk group (bench/b64/HOWTO.txt "Disk tests").
- VHD disks on vslop's own engine: a `.vhd` (fixed or dynamic, as
  Hyper-V, Virtual PC, qemu-img or the HCS engine's conversion writes it)
  is read and written in place, as `-hda`, a `-drive`, a vm.cfg disk line
  or a disk attached while the VM runs; the format is taken from the
  file's bytes. The HCS engine uses the same file as it is, so a VM on a
  VHD switches engines with no conversion; the two never open it at once.
  `vslop clone` copies a VHD into a new VHD. Refused with the reason: a
  differencing VHD, VHDX, and snapshots and linked clones of a
  VHD (VHDX, differencing disks, snapshots and linked clones: below). The manager's disk pickers and Attach disk list `.vhd`.
- VHDX disks on vslop's own engine: a `.vhdx` (fixed or dynamic, with
  512-byte logical sectors, as Hyper-V makes them) is read and written in
  place, its log replayed after a crash; the HCS engine runs the same
  file, so a Hyper-V VM's disk opens without converting. `vslop -create
  disk.vhdx MB` makes one, `vslop clone` copies into one, Attach disk and
  `disk attach` take one. Refused with the reason: 4096-byte logical
  sectors (docs/DISK_FORMATS.md).
- Disk snapshots and linked clones of VHD and VHDX disks: `vslop
  -snapshot` and the manager's snapshot actions make differencing VHDs or
  VHDXs (`Snapshots/{UUID}.vhd`, `.vhdx`) instead of refusing, with the
  same crash-safe take, restore, delete (merge) and repair as for VDI,
  live take and restore included; `vslop clone --linked` makes the
  clone's image in the source's format. The HCS engine runs such a VM on
  its current differencing file with its parents (the VM is given access
  to each). Differencing VHDs and VHDXs made elsewhere open on the native
  engine when their parents are in the VM's folder; every parent path is
  checked (no links, devices, UNC or paths outside the folder; identity,
  size and depth checked; SECURITY.md "VHD and VHDX chains"). A VHDX left
  with a log to replay now opens read-only with the replay held in
  memory, the file unchanged.
- An empty CD drive in every VM started without `-cdrom` or
  `-guest-tools` (`-cd-drive on`, the default; `-cd-drive off` or vm.cfg
  `cd-drive = off` leaves it out), so a disc can go in while the VM
  runs. The VM window's Devices > Insert disc... opens a file picker for
  any disc image, and Insert Guest Tools CD and the control port's
  `cdrom insert` work without a CD given at start. The drive goes on the
  highest free AHCI port or the IDE secondary master, so disks keep
  their places and the boot order is unchanged. Machine snapshots and
  saved states taken without the drive (by older vslops too) still load,
  and the disc in the drive no longer refuses a load (docs/USAGE.md
  "Changing the disc while the VM runs").
- Removing a disk that has snapshots: `vslop -snapshot VM detach-disk
  DISK merge|keep`, and in vslop-manager Settings > Storage > Remove,
  which asks. `merge` deletes that disk's snapshots, merging its layers
  into the disk's own file, which then holds the disk as it was last;
  `keep` sets them aside in snapshots.cfg, untouched, to merge later. In
  both cases the other disks keep their snapshots, and the next snapshot
  is no longer refused with "put the disks back in vm.cfg". A
  snapshots.cfg with a disk set aside has new keys (`aside`,
  `aside-top`, `aside-images`), which a vslop older than 0.7 refuses
  (docs/VM_FORMAT.md, docs/USAGE.md "Disk snapshots").
- Combine a VM's snapshots: `vslop -snapshot VM combine -yes` and
  vslop-manager's Snapshots > Combine... delete every snapshot and leave
  each disk one image holding its current state, at the path vm.cfg
  names (a raw base stays raw, a VDI base becomes a dynamic VDI with the
  same UUID). Without `-yes` the command lists the snapshots and saved
  running states it would delete and changes nothing; the manager asks
  with the same list. The new image is written next to the old one and
  renamed over it before any snapshot file is deleted, so a crash or a
  full drive leaves a VM that starts with its current state; `repair`
  undoes or finishes it. Refused while the VM runs and for linked clones
  and their sources. A disk set aside by `detach-disk ... keep` is
  combined too (its file then holds the disk as it was last and leaves
  the snapshots); the list and the manager's question name it. One that
  lies outside the VM's folder is refused with the command to merge it
  first (`detach-disk PATH merge`). Raw and VDI disks only: with a VHD or
  VHDX disk, combine and `detach-disk` are refused before anything
  changes (delete the snapshots one by one).
- Progress for deleting a snapshot, for combining and for `detach-disk
  merge`: vslop prints
  `Merging: 1.2 GB of 3.4 GB (35%)` on one updating line, counting the
  snapshot images' data blocks it has read (so it ends at 100%), and the
  manager's Snapshots window shows that line with a bar that fills,
  instead of only a busy marquee.
- Drag and drop of files between the host and the guest, through the
  guest agent, off by default and turned on per VM (vslop-manager
  Settings > Shared folders > "Drag and drop", or `-agent-files both`).
  Files dropped together on the VM window, or chosen in Devices > Send
  files to the guest..., go as one batch; the window's title shows the
  progress and how many arrived, and the 0.7 guest agent (protocol 3)
  opens its Downloads\vslop folder once they are all in (Linux:
  `xdg-open` on a desktop, `--no-open` to stop it). The manager also sets
  the host folder files from the guest go to ("Files from the guest go
  to", `-agent-dir`). Files from the guest whose names Explorer would
  read just by showing the folder (`.lnk`, `.url`, `.scf`,
  `desktop.ini`, ...) get a `_` at the end of the name, and a run takes
  at most 10000 files from the guest. Older guest agents keep working
  without the folder being opened once per drop.
- Seamless mode on Windows hosts: View > Seamless mode (Host+S) shows
  only the guest's windows, and its taskbar, on the host's desktop -
  the VM window drops its frame, stays where it was at the
  guest screen's size (moved only as far as needed to fit the monitor) and is shaped to the windows the 0.7 guest agent
  reports (protocol 3, WIN_WATCH/WIN_LIST); clicks beside them reach the
  host's own programs. The host key + dragging with the left button moves
  all the guest's windows together, to another monitor too, unseen by the
  guest; the normal window then comes back at the new place. For Windows guests and Linux guests on X11 (the
  guest tools install `wmctrl` and `xwininfo`; Wayland cannot report
  windows), with a USB or virtio tablet, on the native engine. It ends by itself when the agent
  goes away or the guest screen changes size. Design and limits:
  docs/SEAMLESS_DESIGN.md.
- A microphone for the guest: the HD Audio card now has a microphone jack
  that Linux's and Windows' built-in drivers show as a microphone. It is
  off by default, and the guest then records silence. `-mic on` (vm.cfg
  `mic = on`, vslop-manager Settings > Sound "Microphone") gives the guest
  this computer's default microphone (Windows: WASAPI; Linux: ALSA).
  vslop opens it only while the guest records and closes it when the
  recording stops. The VM window's Devices > Microphone and the control
  port's `mic on|off` switch it while the VM runs. The guest's rate and
  format (44.1/48 kHz, 16-bit, mono or stereo) are converted. Snapshots
  of a VM with sound from older versions still load (docs/USAGE.md
  "Microphone").
- Several monitors: `-monitors N` (1-4, default 1; vm.cfg `monitors`,
  vslop-manager Settings > Display > Monitors) gives `-vga virtio` N
  displays. The guest sees N connected outputs, each with its own size;
  on a Windows host each of monitors 2-4 has its own window ("NAME -
  Monitor 2"), which shows that monitor, asks the guest for its size when
  resized, takes keys, and with the USB or virtio tablet sends the pointer
  in coordinates of the whole desktop (the monitors side by side, left to
  right, or as the guest arranged them when it shows them from one
  framebuffer: X11 desktops, the console; Wayland keeps the number
  order). Its X disconnects the monitor (the guest sees it unplugged);
  the VM window's Devices > Monitors and the control port's `monitor N
  on|off` connect and disconnect monitors 2-4 while the VM runs, and a
  snapshot keeps which are connected. Linux guests (virtio_gpu) use every monitor.
  **Windows guests with viogpudo show monitor 1 only**: that driver
  draws on its first output alone. Monitors work with and without
  `-gpu3d`. The control port's `screen`, `screenshot`, `resize` and
  `mouse` take `monitor=N` as their last word, and `-vnc` takes
  `,monitor=N`. Snapshots keep monitors 2-4 in a new optional section; a
  snapshot of one monitor is written as before, and an older snapshot
  loads as one monitor.
- Network cable: each card's cable can be pulled out and plugged in while
  the VM runs, from the VM window's Devices > Network cable (one item per
  card, ticked while connected; also in the host key's pop-up menu) or
  the control port's `nic N link on|off` (`nic` lists the cards). The
  guest sees the link go down and up as from real hardware (e1000e:
  STATUS.LU, the PHY's link bits and the link-change interrupt;
  virtio-net: the LINK_UP status and a configuration interrupt), and no
  frames move while it is out. `link=off` on a `-net`/`-nic` card or a
  vm.cfg `net` line starts it unplugged. Snapshots keep a pulled cable;
  older ones load connected (docs/USAGE.md "Network cable").
- A disk can be made larger while the guest runs: the control port's
  `disk grow DISK SIZE` (`disk list` names the disks), the VM window's
  Devices > Grow disk, and vslop-manager's Settings > Storage > Size...,
  which now works on a running VM. For the boot
  disk on NVMe (the guest gets the Namespace Attribute Changed event,
  which vslop's controller now offers) and disks on virtio-blk (a
  configuration change). A SATA or IDE disk cannot tell the guest and is
  refused with the reason. Only larger, never smaller; the partition is
  extended in the guest afterwards. Raw images and dynamic VDI, VHD and
  VHDX; with a fixed one, shut the VM down first. Tested with Linux
  guests.
- The CPU limit changes while the VM runs, whatever the guest: the control
  port's `cpu limit PERCENT`, the VM window's Machine > CPUs...,
  vslop-manager's Settings > System. `-cpu-limit` now works on Linux too,
  and holds back the guest CPUs only, no longer the whole vslop process
  (its window, disk and network helpers), so vslop may use a little more
  than the percentage; the percentage means the same as before.
- A Linux guest's CPU count changes while it runs, in a VM started with the
  new `-max-cpus` (`max-cpus`; vslop-manager's Settings > System, "CPUs
  can be changed while running"): `cpu count N`, or a slider in the VM
  window's Machine > CPUs... and the manager's right-click > CPUs.... VMs
  without it are as before. The guest tools for Linux switch an added CPU
  on. Windows guests take an added CPU only at their next start
  (docs/CPU_HOTPLUG.md).
- Neither of these two works with `-engine hcs` yet.
- A VM's memory can be changed while it runs, up to a maximum set before
  the start (`-mem-max`, vm.cfg `mem-max`, vslop-manager's Settings >
  System): the control port's `memory set SIZE` and `memory`, the VM
  window's Machine > Memory... and vslop-manager's right-click > Memory...
  Memory the guest gives back returns to the host. The guest needs a
  virtio-mem driver (Linux: `virtio_mem`; Windows: `viomem`, now on
  the guest tools disc). Without a maximum nothing changes. Not on the HCS
  engine (greyed there).
- Linux guests: right-click > "Send to VirtualSlop host" in GNOME Files,
  Caja, Nemo, Dolphin and Thunar, added by the guest tools' `install.sh`
  (run it again; `--no-send`, `--remove-send`), with a notification saying
  whether the files arrived or why not. `vslop-agent send` has `--wait`,
  and its exit status is 1 when a file was not sent.

### Changed
- The guest tools disc is one tick box: always the `vslop-tools.iso` that
  came with vslop, so a VM gets the new guest tools after an update. The
  file to choose is gone (one named in an older vm.cfg is read as "on").
  The VM window has the same tick, Devices > Guest Tools CD, in place of
  "Insert Guest Tools CD"; with the HCS engine it is for the next start.
- The UEFI firmware that comes with vslop shows the VirtualSlop logo
  instead of TianoCore's. Ubuntu's boot screen takes it from there and
  shows its own logo below. The firmware's measurements (TPM) change with
  it: a Windows guest with BitLocker may ask for its recovery key once.
- The VM window's Devices > USB devices > "Attach a shared device..." and
  "Detach a device..." show a list of the devices by name instead of
  asking for a bus ID (Windows).
- The guest tools disc has `install.cmd` (Windows) and `install.sh` (Linux)
  in its root; the ones in `windows` and `linux` still work.
- Release packages: the guest agent is only on the guest tools disc
  (`vslop-tools.iso`, in every package), no longer a separate file beside
  vslop.
- The guest agent's file transfer (`-agent-files`, vm.cfg `agent-files`)
  is off by default: drops on the window, the control port's `drop` and
  the guest's Send to > VirtualSlop host need `agent-files = both` (or the
  manager's new "Drag and drop" tick box) for the VM. A VM that used file
  transfer before needs that line. The clipboard stays on.

### Fixed

- Security, from an outside review of 0.7.0-rc1 (SECURITY.md "Review of
  0.7.0-rc1"): a VM's folder and the files in it are made private before a
  start also when another Windows user was given access to them, and the
  start is refused when one of them belongs to another user; an
  elevated vslop with `-engine hcs` stops the VM when it cannot give up its
  privileges; a very long `%LOCALAPPDATA%` is refused; on Linux every
  thread enters the sandbox's file rules by itself, and vslop stops when
  the kernel refuses one; the size of a device or
  pipe in a shared folder cannot be set, not even by opening it; and a
  file from the guest never replaces one on file systems such as NFS.
- The fast view's log in a Windows guest (`-engine hcs`) no longer gives a
  huge or negative "made in" time when a lost desktop duplication could
  not be made again at once.
- HCS: "Starting the fast view" no longer stays over the guest's picture
  when the fast view does not start; it goes after 5 seconds, and
  "Booting" after 2 (it was 2 minutes). The log says what is missing.
- Files sent from the host to a guest: a file that does not fit on the
  guest's disk is refused at once instead of filling it, and shortcuts and
  folder settings (`.url`, `.lnk`, `desktop.ini`, ...) get a `_` at the end,
  as files from a guest already do. Needs the guest tools of this version.
- Windows guests: copy and paste and files between the guest and the host
  stopped about a minute after the logon, when the agent's service started:
  the service never let the agent of the user's session in, and would have
  crashed if it had. They go on through the service now, also when the
  host goes away and comes back or another user takes the console. Both
  logs say why a connection is refused. Install the new guest tools.
- Seamless mode: the window no longer vanishes when the guest has no
  window open (all closed or minimized): the guest's whole screen shows.
  A window restored in a Linux guest shows at once.
- Windows guests: "Send to > VirtualSlop host" shows the vslop icon.
- Seamless mode with a Linux guest: the guest's windows were cut out at
  the wrong place (a window at 70,27 as if at 140,54), and with two
  monitors the whole desktop stayed visible. The guest agent now takes
  the places from `xwininfo`, adds title bars, cuts off shadows and leaves
  out minimized windows. Needs the new guest tools.
- vslop-manager could crash, or act on the wrong VM's name, when you came
  back to it from another program just as one of its windows closed: it
  read the library again at once and freed the VM it was working on. Now it
  reads it when it is idle.
- A VM whose memory can grow (`-mem-max`) and that is to start with more
  than `-m` (`-mem-now`) got none of the rest when the PC had too little
  free for all of it. It now gets what fits, in steps of 128 MB.
- Fast view (`-engine hcs`): mouse movement that waits in the guest is
  added up instead of replayed event by event, and the guest's input runs
  before a game's own threads. A mouse with 1000 events a second could
  otherwise queue up in a busy guest, with every key press behind it.
- Windows guest tools: installing again while shared folders were in use
  stopped at `virtiofs.exe` ("Access to the path is denied") and left out
  everything after it: the other drivers, the agent and the fast view.
- Windows guest tools: installing again while the old guest agent could not
  be stopped ended the whole install at `vslop-agent.exe`. The new program
  now takes its place even while the old one runs (the installer then asks
  for a restart); if that fails, the old one stays, the other tools are
  installed and the problem is counted at the end. The same for the fast
  view's programs.
- Alt+Tab, Alt+Esc and Ctrl+Esc go to the guest while the VM's window is
  active, with vslop's own engine too (Windows hosts); Alt+Tab and Alt+Esc
  also while the pointer is over the guest's picture. Input > Alt+Tab goes
  to the guest switches it off.
- vslop's messages about the guest agent (connected, disconnected, files)
  end with the time of day.
- The VM window's menus say why an item is greyed when the engine cannot do
  it (Memory..., CPUs..., Seamless mode and others with `-engine hcs`), as
  vslop-manager's already did.
- vslop-manager: OK in Settings no longer removes words from a VM's debug
  line that have no tick box there (written by hand, for example `vgpu`).
- Ubuntu 24.04 (GNOME 46) could stay on a black screen after the login, or
  instead of the login screen, until you switched to a text console and
  back. It is a fault in GNOME: when the mouse moves just before its first
  picture, it never draws one. vslop now holds mouse movement back from the
  guest's start until its desktop or login screen has drawn and shows a
  mouse pointer (two minutes at most). Buttons, the wheel and the keyboard
  are not held, and a click or the wheel ends the wait.
- Linux guests with GNOME on Wayland (Ubuntu): a gear icon no longer blinks
  in the dock every second while the guest agent runs. The agent looked at
  the clipboard once a second with `wl-paste`, which has to open a tiny
  window on GNOME and takes the keyboard focus for a moment. Now XWayland
  tells the agent when something was copied, and the text goes both ways
  without a window. A copy also reaches the host at once instead of within
  a second. The agent on the new guest tools disc is needed: run its
  `linux/install.sh` again. Other desktops work as before.
- The fast view's window receives and draws in two threads: a graphics card
  that a game keeps busy, or a slow display, no longer holds up the guest's
  next frames; the newest is drawn.
- The fast view is faster with 3D games: the next frame is copied from the
  graphics card while the last one is packed (before, one after the
  other), packing uses SSE4.1 (a fifth to a third of the time on our test
  machine), a frame that waited for a slow connection is replaced by a
  newer one, and the capture's threads run before the game's. Needs the
  new guest tools.
- The fast view keeps its picture while a full-screen game makes Windows
  end the guest's desktop duplication again and again: the slower capture
  (GDI) goes on without a pause, a thread of its own tries duplications,
  with longer pauses between the tries, and the picture comes from one
  only after it has delivered frames and lasted a moment. Before, each
  try stopped the picture for 0.3 to 2 seconds. A duplication that ends
  early is first made again at once, up to five times. The picture also starts
  at once after a logon, a lock or a change of display. Needs the new
  guest tools; old and new guest tools work with old and new vslop.
- A disk that a VM's vm.cfg names through a linked folder (a symlink, a
  Windows junction) and that its snapshot froze was not refused when
  given to another VM (`-hda`): only the read-only warning came, and the
  guest got write errors. The snapshot's data was not changed.
- The mouse, the keyboard and the guest's clock no longer stutter while a
  guest writes heavily to a virtio-blk or NVMe disk. These disks ran each
  request's host read, write and flush (and a VDI's or VHDX's block allocation)
  while holding the lock every guest CPU, the window's input and the timer
  need, so one slow host write held them all up, up to more than a second
  on a busy host disk. Each virtio-blk disk and the NVMe controller now
  have a worker thread that does the host I/O without that lock; the guest
  CPU that asked goes straight back to the guest. Requests are still run
  one at a time in order, a flush still waits for the writes before it,
  snapshots wait for the workers to finish, and the image formats are
  unchanged.
  `VSLOP_DEBUG=diskinline` turns the workers off
  (docs/DISK_LOCKING.md).
- vslop-manager: the "Show:" row above the VM list sometimes took half the
  window until the window was resized.
- Linux guest tools: on an X11 desktop that does not follow the VM
  window's size itself (Xfce, as in Kali), the agent now switches the
  screen to it (`--no-resize`: off).
- The VM window (vslop's own engine, and the Hyper-V engine's fast view):
  a key held while the window loses the focus (Alt+Tab) or, on vslop's own
  engine, while its menu opens is let go in the guest. Alt, Ctrl or the
  Windows key stayed down there, so letters acted as shortcuts until that
  key was pressed again.
- Guest tools: the fast view's service (VSlopScreen) stayed idle when it
  started before Windows showed it Hyper-V's display; it now looks for the
  device itself and keeps looking. The VM's window says when the fast view
  is not connected, and "Booting" goes after 2 minutes.
- Clipboard: text copied a second time reaches the other side again when
  its clipboard has changed meanwhile, or the guest has restarted.
- Guest tools: install.cmd stops an older VSlopScreen service, replaces its
  programs and starts it again, as it did with the agent.
- HCS engine: the VM's window goes away as soon as the VM is off, instead
  of standing still for 5 s until the watchdog ended it.
- HCS engine: Send the Windows key, Ctrl+Alt+Del and Paste in the boot
  view called the wrong function of the RDP control and could crash vslop.
- HCS engine: the Windows key as the host key (`-host-key win`) also works
  in the boot view; the RDP control took it first and the guest's Start
  menu opened.
- vslop-manager: the dot in the State column changes together with its
  text; a VM that had ended kept the green dot until the list was redrawn.
- HCS: vslop.exe no longer stays running after a clean guest shutdown when
  the window's teardown hangs: the cleanup (listeners, compute system,
  access, network, sealing) no longer waits for the window's thread (5 s,
  then without it), the process's exit is bounded, the fast view's
  teardown no longer waits on a lock a stuck thread holds, and each
  teardown step is logged.
- HCS network: vslop's own network is joined whatever flags HNS reports
  (it answers 0 for a network made with DHCP, so 2797c4e remade it at each
  start and would have refused a second VM); the log line names which
  network the VM is on; the answers' key names go to the debug log.
- HCS: the guest shutdown request uses the integration service's form
  first (the other form always fails on Windows 11).
- A guest tools disc of another build than the bundled one is said
  (console.log) and vslop-manager offers to put the bundled disc in its
  place before a start.
- The BitLocker engine-switch dialog and docs no longer say both engines
  always have a TPM: the HCS engine has none without the full Hyper-V
  feature.
- Files dropped on an HCS VM's window go to the guest through the guest
  agent, as on the native engine (not while vslop runs as administrator:
  Devices > Send files then).
- The manager's Screen button on an HCS VM brings the VM's own window to
  the front (the control port's new `window` command); without a window
  (`-display none`, or it could not be opened) it says why, instead of
  being greyed. Snapshots of a running HCS VM are greyed with the reason.
- The user guide (docs/USAGE.md), docs/VM_FORMAT.md and
  docs/HYPERV_ENLIGHTENMENTS.md named 0.7 as the version that brought
  `-tpm-protect`, the TPM's state in snapshots, snapshot formats 6
  (`-hyperv`) and 7 (`-nested`) and the doorbells; 0.6.5 has them. They
  also named 0.7 for x2APIC on by default, which came with 0.6.1.
- AltGr characters (`| { } [ ] @ \ $ €` on a Finnish or other Nordic
  layout) could type nothing in the VM window and the `-attach` viewer on
  a Windows host: the left Ctrl Windows makes up for AltGr could reach the
  window before its right Alt (a low-level keyboard hook, vslop's own with
  `-host-key win` or another program's, is called between the two) and
  went to the guest, which then saw Ctrl+AltGr; its key-up could then be
  dropped, leaving Ctrl held. A lone left Ctrl now waits up to 40 ms for its right
  Alt; the guest gets right Alt (E0 38) alone, and a real left Ctrl is
  passed on in order (at once when another key follows it).
- `vslop -snapshot VM repair` matches an interrupted operation's
  `pending` value whole: a damaged value such as `delete 1x` was read as
  `delete 1` and deleted snapshot 1; now anything but the exact forms
  only finishes the cleanup. The refusal that lists vm.cfg's disks and
  the snapshots' disks, and the combine list, print the disk names from
  snapshots.cfg through the terminal filter.
- `vslop set NAME uuid=...` changed the UUID of a VM whose TPM state is
  encrypted for the Windows user (`tpm-protect = user`). The encrypted
  state is bound to the VM's UUID, so the TPM's keys were lost at the next
  start (BitLocker then asks for its recovery key). It is refused now while
  the state file is encrypted, also when vm.cfg already says
  `tpm-protect = none` but the VM has not started since, saying to keep
  the UUID or to turn tpm-protect off and start the VM once first.
  vslop-manager's Settings looks at the state file the same way.
  `vslop clone` says that the TPM's state is not copied (the clone gets a
  new UUID and a new, empty TPM).
- A download through the NAT could stop for good after the guest dropped
  segments and then opened a window smaller than what was in flight: the
  retransmission timer went back but sent nothing, and no later timer was
  due. It resends at once now. This was the stall that kept virtio-net's
  queue notifies off the doorbells; on Linux they are doorbells by
  default again, as virtio-blk's (`VSLOP_DEBUG=dboff` turns them off;
  Windows keeps them off unless `VSLOP_DEBUG=doorbells`).
- Windows: the VM window did not move while dragged by its title bar; it
  jumped to the new place when the mouse button was released. It now
  follows the mouse, and the picture is repainted at most 30 times a
  second (without smoothing) while the window is moved or resized.
  `VSLOP_DEBUG=frame` prints each move: how long, how many steps, the
  "show window contents while dragging" setting.
- Webcams that stream over bulk endpoints (UVC bulk) through host USB
  passthrough (`-usbdev`, usbipd-win) lost frames: 28% of the larger
  camera's frames with an idle guest, 81% with its CPUs busy, and
  sometimes a cut-off picture. The xHCI sent one bulk transfer at a time
  and waited for its whole round trip, so the camera often had no read
  pending and dropped data. Bulk IN endpoints now have up to 8 of the
  guest's queued transfers at the device at once, completed in order;
  an error or Stop Endpoint cancels those behind it (owner's Windows
  host: 28.5% -> 4.6% idle, 81% -> 7.7% busy). The USB/IP receiver thread
  now also completes each transfer into the guest itself instead of
  waiting for guest CPU 0 to be interrupted and to poll, and the control
  port's `stat` shows per endpoint the transfers in flight, the delay
  from the device's answer to the guest's event and how often the guest
  had no transfer queued. Since that showed the guest's own short
  stalls (the uvcvideo driver keeps only 5 transfers queued, about one
  burst's 5 ms), a webcam's bulk stream is now read ahead: after the
  guest commits a UVC streaming format, up to 24 reads of the stream's
  transfer size wait at the camera whatever the guest has queued, and
  the guest's transfers take their data in order.
- Sound and the microphone no longer break up when the guest keeps its
  first CPU busy or idle: the HD Audio card's streams were moved only
  when that CPU left the guest, which can take tens of milliseconds, so
  the speakers got gaps of silence and the microphone lost up to 45 % of
  what it heard (an Ubuntu guest on Windows: 263 underruns in 18 s of
  playback; 102399 frames skipped and 110292 dropped for 270189
  recorded). A sound clock thread now runs both streams every 2 ms,
  whatever the guest's CPUs do, and the guest's sound interrupts come on
  time. The host's speakers and microphone run on their own clocks: a
  small rate correction (at most 0.5 %, inaudible) that learns each
  device's clock difference keeps the buffers
  between them and the guest at a steady level, so long streams neither
  run dry nor overflow and the microphone is no longer cut back in
  bursts. Windows: three 20 ms buffers ahead (was two), the sound threads
  at high priority; after an underrun playback waits until its buffer has
  refilled instead of stuttering. A pause no longer counts as lost sound.
  The control port's `stat` has three new lines, `audio out:`,
  `audio in:` and `audio clock:` - buffer level (min/avg/max), the rate
  correction and the learnt clock difference, the longest gap, and the
  sound clock thread's period and waits - and the `audio:` line
  says how much silence the underruns cost and why microphone frames were
  lost (docs/USAGE.md "Sound statistics").
- Shutting a guest down through the guest agent, then its power button:
  the button is pressed once. When the agent's answer and the timer came
  at the same moment it could be pressed twice, and a shutdown asked for
  again just as the old time ran out could still switch the machine off
  (SEC-016).
- The files a vm.cfg names for vslop to write or read (`capture=`,
  `dns-log=`, `dns-hosts=`, `audio = wav:`) stay in the VM's folder also
  when a folder in it is a link (a symbolic link, a junction): a link that
  leads out of it is refused, and the message says so. A VM folder that is
  itself reached through a link works as before. The WAV file named in a
  vm.cfg is now private to the user, like a capture, and these keys are
  refused when the path of the VM's folder has a comma in it (SEC-015).
- Snapshots and saved states are refused when the VM folder's `Snapshots`
  is a link that leads out of the folder.
- Windows guest tools: the guest agent could not open its port, after any
  number of restarts ("cannot open the port (error 5: access denied)",
  control port: "guest agent not connected"). `install.ps1` read a fresh
  port, which has no access setting of its own yet, as "cannot be read"
  and skipped it without a word, while it said "agent port opened to
  the desktop user". It now opens such a port to interactive users as
  intended (SYSTEM and Administrators keep it; services and other
  non-interactive accounts stay out), asks for a restart of Windows, and
  records what the port had, so `-UninstallAgent` gives it back to
  SYSTEM and Administrators only.
- Windows guest tools: the `vslop-agent-svc` service was never made
  (`sc.exe` printed its usage and "could not create the service
  (1639)"): under Windows PowerShell 5.1 the program path with its
  `--service` argument reached `sc.exe create` split in two. The service
  is now made with `New-Service`, then given its own virtual account and
  delayed start, and started only once it verifiably runs the agent as
  `NT SERVICE\vslop-agent-svc`; one that does not verify or does not
  start is removed, leaving the Run-entry agent working alone. Its rights
  are granted only once the service exists (its account could not be
  looked up before). An agent from an earlier disc is stopped, its
  service first, and replaced; an earlier service that does not match is
  made again. New `install.ps1 -NoService`: the agent without the
  service.

## [0.6.5] - 2026-12-28

### Added
- `-tpm-protect user` (Windows; vm.cfg `tpm-protect`, vslop-manager
  Settings > Security "Encrypt the TPM's state for this Windows user"):
  the TPM's state file encrypted for the Windows user with DPAPI and tied
  to the VM's UUID, so a copied VM folder or backup does not give away
  BitLocker's or Windows Hello's keys. Off by default: the VM then starts
  only for that user on that computer. Turning it on or off converts the
  file at the next start; a file that cannot be decrypted stops vslop with
  the reason instead of starting with an empty TPM. The Linux build takes
  only `none`.
- Machine snapshots and saved states hold the TPM's permanent state
  (keys, NV memory, counters), and a load puts it back and writes it to
  the `-tpm` file before it says OK: loading a snapshot rolls the TPM
  back with the rest of the machine. Before, a snapshot held only a hash
  of that state and was refused once the guest had changed the TPM
  (Windows does, all the time). With `-tpm-protect user` the copy in the
  snapshot is encrypted as the file is; a snapshot with a TPM is made
  readable by its owner only. Older snapshots load as before; vslop 0.6
  and older refuse the new ones as incomplete. A snapshot from a newer
  vslop that has a section this one does not know in the place of one it
  needs is now refused as a newer vslop's, not as incomplete.
- Snapshots with Hyper-V enlightenments on (`-hyperv`): `snapshot
  save`/`load`, live snapshots from vslop-manager's Snapshots window and
  save state now keep the enlightenments' state - the synthetic MSRs
  (SynIC, synthetic timers, hypercall and reference TSC pages, guest OS
  id, VP assist page), the SynIC message and event pages and timer state
  the Windows hypervisor holds per CPU, and the partition's reference
  time - instead of being refused. Such a snapshot is format 6 and loads
  only with the same `-hyperv` features (older versions do not load it);
  snapshots taken without `-hyperv` are still format 5 and load in older
  versions as before. A snapshot whose `-hyperv` features differ from
  the running VM's is refused with both lists named, and the running
  VM is left as it was. On Windows a register that already holds the
  snapshot's value is not written again (the hypervisor refused the
  hypercall page's register once the guest had locked it, so loading
  into the running VM and resuming saved state failed on the owner's
  Windows 11 machine), and before a load changes anything each CPU is
  asked whether it can take the state; a CPU that still refuses its
  state partway stops the machine with the CPU and the reason named and
  says that the snapshot file is unchanged. `VSLOP_DEBUG=hyperv` logs
  each register's value before and after and Windows' answer.
- Snapshots while a hypervisor runs in the guest (`-nested` with VMX or
  SVM switched on: KVM, VirtualBox, WSL2, Hyper-V or VBS in the guest):
  `snapshot save`/`load`, live snapshots and save state now keep that
  hypervisor's state - on AMD its host save area and, with a VM of its
  own running, that VM's control block; on Intel its VMXON region and
  current VMCS - instead of being refused. Such a snapshot is format 7
  and loads only with `-nested` (older versions do not load it);
  snapshots taken with VMX/SVM off are format 5 or 6 as before. On a
  Linux host the load is first tried on each CPU: when KVM refuses the
  hypervisor's state (for example a snapshot from another processor
  maker's machine), the load is refused and the running VM is left as
  it was. On Windows this needs `WHvGetVirtualProcessorState`'s nested
  state; without it the save is refused with the reason.
- A live snapshot load whose machine state is refused after the disks
  switched no longer leaves the disk-snapshot operation half done (the
  next start said "a snapshot operation was interrupted (cleanup)"): the
  old images' cleanup is finished at once.

### Changed
- The VM window's title carries the version of vslop that runs it
  (`NAME - vslop 0.6.5`), as vslop-manager's does; so does the manager's
  screen viewer for a VM that runs as a service.
- `-vga virtio`: `VSLOP_DEBUG=vgpu` (or `debug vgpu` on the control port
  while the VM runs) logs every virtio-gpu command - its type, resource,
  scanout and context ids, rectangle and fence - and its answer, held
  fence answers as they go back, cursor image changes, display events and
  device resets (at most 2 million lines a run). The control port's
  `stat` line for virtio-gpu also says what waits in each queue, the last
  fence answered, the answers held, and an interrupt waiting behind a
  masked MSI-X vector. With no scanout while the driver runs it says the
  screen is black, as it is (it said the VGA was on screen).
- Linux: virtio-blk queue notifies are doorbells by default (KVM
  ioeventfd): the guest's write no longer stops its CPU, and vslop's
  doorbell thread keeps looking for the next notify for 50 us before it
  sleeps. virtio-net's are not (only with `VSLOP_DEBUG=doorbells`): with
  them a download through the NAT stalled. Under KVM (nested) a 4 KB read at queue depth
  1 went from 11.3 to 7.0 us (88k to 143k IOPS) and one notify write from
  10.3 to 6.9 us. `VSLOP_DEBUG=dboff` turns them off, the control port's
  `stat` counts them, doorbells against exits (docs/USAGE.md "Doorbells").
  Windows keeps them off unless `VSLOP_DEBUG=doorbells` (WHP doorbell
  events work, but the thread woke too slowly there: a 4 KB read at queue
  depth 1 took 152.5 us against 9.4 us through the exit).
- UEFI boots start faster: the firmware's variable store (the flash chip
  under `-bios-vars`, and a firmware image's own store) is now mapped into
  the guest read-only while the chip is in its normal read mode, as QEMU
  does, so the firmware reads it without a VM exit per read. Writes still
  go through the flash commands; while a command is under way the store
  is unmapped and reads give the chip's status again. On the Linux
  development machine (KVM), vslop's bundled OVMF went from 3.3 s and
  418,000 exits to 0.8 s and about 92,000 exits before its first console
  line (device-memory exits in the first 5 s: 368,000 before, 40,000
  after). Snapshots, resets,
  `-bios-vars` saving and Secure Boot variables behave as before; where
  the hypervisor cannot map read-only, vslop says so once and reads exit
  as before.

### Fixed
- An option vslop does not know no longer just prints the long help:
  it says which option and why, in one line (`unknown option -x`,
  `-m needs a value after it`, `-timeout is an option of vslop's Linux
  build only`), and a command line with nothing to boot says so.
  `vslop -help` prints the help.
- `-gpu3d on`: a guest program waiting for an OpenGL query's result (a
  timestamp or occlusion query; GNOME's compositor waits so for its frame
  timings) no longer waits for ever. The renderer wrote a result that was
  not ready at once only when one of its own fences completed, and vslop
  made none: the guest read the query back thousands of times a second
  and the desktop froze before the login screen (Ubuntu with Linux 7.0
  and GNOME 46). vslop now has the renderer check its queries after the
  guest's work has run, at most every 2 ms while work keeps coming.
- TPM: a command no longer waits for the TPM state file write. The write
  (create, flush to disk, rename; once a second at most after a change)
  ran on the same thread as the commands, so a slow host disk or a virus
  scanner held the guest's next command up past the timeouts of Linux's
  TPM driver and of tpm2-tss (1 s for its first command). It has a thread
  of its own now. `VSLOP_DEBUG=tpm` gives each command's time queued, run
  and until the guest saw it, and each file write's time; the control
  port's `stat` has a `tpm:` line (commands, the slowest, what is waiting).
- Linux: a device that leaves work for CPU 0's poll from vslop's doorbell
  thread (virtio-net's transmit, virtio-rng) now wakes CPU 0; it waited
  for CPU 0's timer before, which stalled a network connection.
- After a snapshot load a Linux guest with several CPUs could mark its
  TSC unstable ("clocksource: timekeeping watchdog ... skewed ... acpi_pm",
  CPUs ahead of each other) and fall back to a slower clock. On Windows
  each CPU's TSC was read and set at its own moment while the others ran
  on, leaving them apart; every CPU's TSC is now taken as of one moment.
  The ACPI PM timer, PIT and CMOS clock are saved and loaded as of that
  moment too: a save took them later (after a live snapshot's disk work),
  and a load set them before applying the other devices while the TSCs
  were set only afterwards, so after a load they stood ahead of the TSC
  (158 ms in the owner's test). On Windows, where the TSC is written
  (no settable TSC offset), each CPU's TSC is written again just before
  it first runs after the load: a written TSC that waits for its CPU to
  run would stand still until the resume, and CPU 0, which starts last,
  came out behind the others ("CPUs 1-3 ahead of CPU 0").
- UEFI VMs made in vslop-manager with the one-image firmware (`OVMF.fd`,
  the Preferences default) kept no UEFI variables from one start to the
  next: their vm.cfg had no `bios-vars`, so every start began from the
  image's own store - boot entries the guest made were lost, and the disk's
  fallback loader made the boot entries again and reset the guest at
  every start (the "boots twice"). New VMs now get their own store
  (`bios-vars = OVMF_VARS.fd`, made from the image's store at the first
  start), as with the split firmware. Existing VMs are not changed:
  Settings > Security has "Keep UEFI variables" (off for such a VM), the
  details pane says "UEFI variables: not kept between starts", and vslop
  says so in its log when the guest first writes a variable without a
  store. A `-bios-vars` file that exists but cannot be read is refused at
  start instead of being replaced by a fresh store from the template.
  `VSLOP_DEBUG=fwvars` traces the store: where it came from, the
  firmware's flash accesses, each save. (`efibootmgr -t` is no test of
  this: OVMF writes its own boot timeout at every boot.)
- IDE and AHCI disks now keep the guest's writes safe when the host
  loses power or crashes. They said they had no write cache, so guests
  took every finished write as being on the disk while it was still in
  the host's cache, and FLUSH CACHE (EXT) answered at once without
  flushing. Now they say they have a write cache, so guests send
  flushes, and a flush reaches the host's drive (FlushFileBuffers on
  Windows, fdatasync on Linux) before it is answered. SET FEATURES 82h
  (the cache off, as Windows' "Enable write caching on the device" or
  `hdparm -W0`) flushes every write, and an NCQ write with FUA is
  flushed. A failed host flush is the guest's disk error. NVMe and
  virtio-blk already flushed.
- AHCI: a flush (FLUSH CACHE, an NCQ write with FUA) no longer holds the
  guest's CPU in its command register write while the host's drive
  flushes, and no longer keeps the other CPUs out of every device
  meanwhile: vslop's AHCI thread does it with the devices let go. A
  Linux guest's fsyncs had it log `workqueue: blk_mq_requeue_work hogged
  CPU for >10000us`, more and more often. Under KVM, four parallel
  writers each fsyncing 150 files: register writes over 1 ms went from
  about 410 (up to 231 ms, every one a flush) to none; 6.8 us on average
  instead of 300-345.

## [0.6.4] - 2026-12-27

### Added
- `-priority` (Windows; vm.cfg `priority`, vslop-manager Settings >
  System "Guest CPU priority"): raises only the threads that run the
  guest CPUs. On the owner's 8-core host (SMT off) a browser speed test took
  10-27% of every guest CPU's time at normal priority, with stalls up to
  19 ms; with the process at high priority 1.0%, longest 1.3 ms; with
  `critical`, the default there, 1.2%, longest 1.1 ms, and the host
  stayed usable with every guest CPU busy. Values:
  `normal`, `above`, `highest`, `critical` (time critical), `mmcss` (the
  Multimedia Class Scheduler's Games task: it cut every stall at about
  2 ms, but holds a busy thread back a fifth of the time), `high` (the
  whole process, as `start /high`); `auto`, the default: `critical`
  while the host keeps two logical processors the guest does not have,
  else `above`. `highest` did not help (6.6%, 10.4 ms): Windows' boosts
  of other programs' threads pass it. One start-up line says what the
  threads got. The Linux build accepts it and keeps normal priority.
- `-cpu-limit PERCENT` (Windows; vm.cfg `cpu-limit`, vslop-manager
  Settings > System "CPU limit (%)"): a hard cap on vslop's share of the
  host's CPU time, counted over all logical processors together, on the
  sandbox's job object. A busy guest pauses when its share is used up:
  for background VMs.
- vslbench64: `make bench64` also builds vslbench64-monitor.iso, which
  shows the guest's lost time and stalls once a second until it is
  switched off (bench/b64/HOWTO.txt "Monitor"). The lost_1cpu and
  lost_allcpu rows are now the median of three runs, stall_max_allcpu
  the longest stall of the three.
- `VSLOP_DEBUG=boot`: where a boot spends its time before the guest OS
  runs. From the machine's start (and after each guest reset) until the
  OS's own driver takes the boot disk, a line per milestone in
  milliseconds - the first exit, the firmware's console lines (OVMF's
  "BdsDxe: loading" and "BdsDxe: starting", when shim or GRUB starts),
  the firmware's ExitBootServices (seen as its virtio devices being
  reset), the OS's first virtio driver and its NVMe, AHCI or virtio-blk
  driver - each with the disk reads, MB, disk time and exits since the
  one before, then a summary line; afterwards it costs nothing.
  vslop-manager has a tick box for it (docs/USAGE.md "Measuring the
  boot").
- `bios = bundled:OVMF_CODE.fd` (also `-bios`, `-bios-vars-from`): the
  UEFI firmware that comes with vslop, next to vslop.exe or in the Linux
  tarball's `firmware/` folder, by its name only. vslop-manager writes the
  bundled firmware that way, so VMs keep working after a new version is
  unpacked into another folder and the old one deleted.
- vslop-manager writes every path inside a VM's folder relative to it
  (`hda = disk.vdi`, `disk = file=Snapshots/{...}.vdi`): a VM folder can
  be moved or copied to another drive whole. Paths outside the folder stay
  absolute. `vslop set` does the same.

### Fixed
- A paused machine no longer wakes its CPU threads every 2 ms: they
  sleep until resume, a control-port request, the debugger or quitting
  wakes them, and look again at least every 100 ms. On Linux with 4 CPUs
  a paused vslop went from about 1900 wake-ups and 2% of a core a
  second to about 50 and almost nothing.
- Windows: while every CPU is stopped (paused, a held disk write,
  crashed), the timer thread looks every 15 ms instead of every
  millisecond and no longer kicks CPU 0 each time, and the still
  picture is repainted 4 times a second, not at the monitor's rate.
- A VM folder moved to another drive (or renamed) whose vm.cfg named its
  files by absolute paths (`G:\VSlopVM\DEV\...`) no longer breaks: at
  Start, vslop-manager finds each missing file inside the VM's folder,
  writes it relative to the folder (the old vm.cfg kept as `vm.cfg.bak`)
  and says what changed; a missing firmware file of an older vslop's
  folder becomes the bundled one.
- A VirtualBox VM (`.vbox` with snapshots) whose folder was moved: vslop
  finds the images that VirtualBox's registry (`VirtualBox.xml` or the
  `.vbox`) still names by their old absolute paths in the `.vbox`'s folder
  and its `Snapshots` folder, checked by their UUID.

## [0.6.3] - 2026-12-27

### Added
- `VSLOP_DEBUG=vpcount` (Windows): every 5 seconds a line per CPU from
  the hypervisor's own counters - how much of the time it ran, the
  hypervisor's part, its thread's CPU time, each kind of intercept with
  its rate and average cost, APIC and guest interrupt counts. A spinning
  guest CPU showed 94-97% run time with the hypervisor at 1-2% on the
  owner's Windows (docs/USAGE.md "Measuring exits").
- Guest RAM kept in memory (Windows, normal pages): vslop asks Windows
  for a working-set minimum of the guest's RAM, so an idle-looking VM is
  not trimmed and paged back in page by page; it says how much it got
  ("guest RAM: Windows keeps 3072 MB of it in memory" for a 3 GB guest).
  A soft minimum: under memory pressure Windows may still page some out.
- vslop-manager: Settings > General's debug traces have tick boxes for
  `exits`, `vpcount` and `gpuflush`; before, those names were lost when
  the settings were saved.
- vslbench64, a 64-bit benchmark OS (`make bench64`, not in the release
  zips): a bootable ISO (BIOS and UEFI, CD or USB stick) that times the
  CPU, memory and what VM exits, interrupts, IPIs and page faults cost,
  on every CPU, under vslop, VirtualBox, Hyper-V, QEMU or real hardware;
  `vslbench-host` runs the same CPU and memory tests on the host, and
  `bench/compare64.py` puts the results side by side (bench/README.md).
- vslbench64 network tests: the benchmark OS drives an e1000/e1000e or
  virtio-net card itself and measures ping, UDP round trip, send and
  receive rates through the VM's NAT against `vslbench-host -net-server`;
  vslbench-host measures the same over 127.0.0.1 as the baseline.
- vslbench64 regression rows, so a later change that makes guests slower
  shows up in a run: lost_1cpu, lost_allcpu (share of time a guest CPU
  spinning with interrupts off did not run) and stall_max_allcpu (the
  longest such gap); gpu_cmd_rt, gpu_fence_rt (virtio GPU control queue
  round trips) and, with `-gpu3d on`, gpu3d_submit_post (how long an empty
  3D submit holds the guest CPU) and gpu3d_submit_rt (to its fence).
  Example results and how to read them: bench/README.md.

### Changed
- 3D acceleration (`-gpu3d on`) no longer holds the guest's CPU while the
  host GPU draws: the guest's 3D command streams and the read-backs of its
  3D screen are queued for vslop's renderer thread (at most 64 jobs and
  16 MB of queued commands), and the guest goes on at once. Its fences
  are answered once the work before them has run, in order. On an Intel
  i5-8250U / UHD 620 host (Windows) the time a 3D submit holds the guest
  CPU fell from 196 µs to 16 µs, all-CPU lost time from 7.2% to 0.4% and
  the worst stall from 6 ms to 0.3-1.3 ms (vslbench64's
  `gpu3d_submit_post`); glxgears in an Ubuntu guest went from 150-225 to
  220-315 FPS. On an AMD 7800X3D host it was 8 µs before and after.
  A switch of the screen to a new 3D resource waits for that resource's
  first read-back (at most 100 ms), so the window never shows a frame
  that has not been drawn yet (this fixed text ghosting and flicker in
  the first test builds of this change). `VSLOP_DEBUG=gpuflush` prints
  every 5 seconds the read-backs, their delay to the window, the held
  switches, the resources and the 3D memory in use (docs/USAGE.md
  "Measuring the 3D screen"); the first 8 refused 3D resources of a run
  say why.
- `-gpu3d on`: a fenced 3D transfer (the Linux guest fences every one) is
  queued for the renderer thread like a command stream, instead of
  holding the guest's CPU while the host GPU copies. The renderer thread
  no longer switches GL contexts on a command stream's way (each switch
  cost about 60 µs on an RTX 3080 host), and on Linux hosts it tells CPU 0
  at once when queued work has run (before, the fenced answer waited for
  CPU 0's next wake, up to 9 ms). An empty fenced 3D submit's round trip
  (vslbench64 `gpu3d_submit_rt`) fell from 235-290 µs to 21-24 µs on an
  AMD 7800X3D / RTX 3080 host (Windows) and from 9.1 ms to 45 µs under
  KVM; glmark2 in an Ubuntu guest on that host went from 1397 to 2287.
  `VSLOP_DEBUG=gpuflush` also times the renderer thread and the answers'
  way back (docs/USAGE.md "Measuring the 3D screen").
- `-net user`: while connections are open, CPU 0 is no longer stopped
  every millisecond to look at the NAT's sockets. A host thread watches
  them (Windows: the events it already had; Linux: epoll) and wakes CPU 0
  when one has news, and the NAT's own timers say when they are next due
  (`net_next_at()`). An idle guest with open connections is left alone,
  and a reply no longer waits for the next millisecond tick, nor for a
  fixed 0.5 ms gap after the last look: the NAT's passes for what the
  network sends now come from a token bucket (a burst of 4, then 2000 a
  second), so an isolated reply is taken at once while a flood still
  makes CPU 0 work no more than before. The guest's own frames, and the
  news that follows a frame it sent (its reply), do not wait for the
  bucket. Internal networks, bridged cards and bandwidth limits are still
  polled every millisecond. On an AMD 7800X3D host (Windows, vslbench64)
  the UDP round trip through the NAT fell from 1020 µs to 46 µs and the
  receive rate rose from 180 to 335 Mbit/s; the send rate fell by about
  12%.

### Fixed
- `VSLOP_DEBUG=exits` prints its lines on Windows. The trace was looked
  at before `VSLOP_DEBUG` was read and stayed off (`src/core/base.c`).

## [0.6.2] - 2026-12-26

### Fixed
- Windows 11 (24H2, 26H2) starts its installer on an Intel host without
  Hyper-V enlightenments. It used to stop right after "Press any key to
  boot from CD" (bug check 5C, HAL_INITIALIZATION_FAILED): CPUID leaf 6
  now says the APIC timer always runs (ARAT), which Windows 11 on Intel
  needs before it uses that timer as its clock
  (`src/core/cpu_timer.h`).

## [0.6.1] - 2026-12-25

### Added
- Fewer and cheaper exits to vslop (Windows): port I/O on every CPU and
  the common device memory accesses (MOV, MOVZX, MOVSX in 32- and 64-bit
  code) are answered directly instead of through the hypervisor's
  instruction emulator. `VSLOP_DEBUG=exits` shows what each kind of exit
  costs; `VSLOP_DEBUG=nofast` turns the new paths off for comparison, and
  `VSLOP_DEBUG=doorbells` tries virtio queue notifies that do not stop the
  guest (WHP doorbells, KVM ioeventfd; an experiment, slower under KVM)
  (docs/USAGE.md "Measuring exits").
- x2APIC, on by default: the local APICs offer x2APIC mode, so a guest
  that turns it on sends IPIs and ends interrupts through MSRs, which the
  hypervisor answers more cheaply than memory-mapped APIC registers (IPIs
  between CPUs 3-4 times faster in the benchmark OS on Windows).
  vslop-manager's Settings, System, "x2APIC"; `-x2apic off` or
  `x2apic = off` in vm.cfg turns it off. On a Windows without the mode
  vslop falls back to xAPIC with a note; snapshots taken before load as
  they did.
- Port 80h writes and ACPI PM timer reads are answered without the device
  lock and go straight back into the guest (`VSLOP_DEBUG=noquickio` turns
  this off); `VSLOP_DEBUG=exits` now splits each exit's cost into vslop's
  handler, the way back into the guest and the hypervisor's own time.
- Windows: guest RAM in normal pages now starts on a 2 MB boundary, so the
  hypervisor can map it with 2 MB entries (`VSLOP_DEBUG=noalign2m`: as
  before).

### Changed
- The website and README: one feature list (with the version each feature
  arrived in and Windows/Linux availability) and one roadmap on the
  overview page, instead of per-feature test logs; progress.html points
  there. The guide is brought up to 0.6 (3D, NVMe, adding disks while
  running, bridged networking, speed limits).
- Every page of the documentation checked against the code; the
  comparison page has a 64-bit benchmark against VMware Workstation and
  QEMU, the download sizes of each, and what vslop does that the others
  do not.
- vslop-manager's New VM makes the disk as a growing `disk.vdi` when the
  library's drive has no sparse files (exFAT, FAT32: most USB disks), and
  says so under the size; a sparse `disk.img` elsewhere, as before.
  Settings > Create disk does the same. `vslop -create NAME.vdi MB` makes
  a growing VDI image from the command line.

### Fixed
- A snapshot that cannot be taken at all (Hyper-V enlightenments on, a
  device that cannot be saved) is refused at once from the VM window's
  Machine menu, Save state and the control port's `snapshot take` /
  `savestate`, instead of after pausing the guest first (a Windows 11
  guest sat on the pause screen a long while before the refusal).
- vslop-manager no longer freezes while a disk is made or resized: New
  VM, Create disk and Size... run vslop on a worker thread behind a small
  window with a bar and Cancel (which stops it and removes what was
  begun). A 30 GB disk on an exFAT USB drive took minutes with the window
  not drawing.
- `-gpu3d on`: Firefox's GPU renderer (WebRender) drew no text in Linux
  guests with Mesa's virgl driver (Ubuntu 22.04's Firefox, among others).
  Its text shader picks a glyph's size with an integer select, which the
  host's GL driver got as a float denormal and could flush to zero. The
  3D renderer now keeps such selects in integers; the about:config
  workarounds are no longer needed.
- UEFI (OVMF) no longer places 64-bit PCI device memory above RAM (at
  32 GB), outside the only window vslop's ACPI tables declare: guests had
  to move those devices themselves (Linux: "can't claim; no compatible
  bridge window"). OVMF is now told to keep them below 4 GB.
- A 3D snapshot load (`-gpu3d on`) whose file holds a 2D resource the
  renderer does not have made that resource in the renderer twice, counted
  its memory twice and tried to upload 3D contents for it from no buffer
  (found by fuzzing; a damaged or crafted snapshot file). Each resource is
  now made once, and only the 3D part's resources get 3D contents.
- NVMe (`-hd-bus nvme`) together with the virtio keyboard and tablet
  (`-virtio-input`): both were PCI device 00:10.0, so the guest saw the
  keyboard and no NVMe disk. With NVMe the virtio keyboard is now at
  00:19.0; every other configuration keeps its PCI addresses. A machine snapshot taken with both does not load (it had
  no working disk). vslop now stops with an error instead of ever putting
  two devices at one PCI address.
- Wrong texts: vslop-manager's network page said there are no bridged
  networks (there are since 0.6, and internal networks since 0.4); the
  Snapshots toolbar tip and the Take dialog said the VM must be powered
  off (Take and Restore work while it runs, with its running state). The
  VM window's Load snapshot... now says that only `-snapdir` snapshot files
  lack the disks, and a Save snapshot of a VM started from its folder names
  the live snapshot it took instead of a file that was never written.

### Known issues
- Windows 11's installer stops after "Press any key to boot from CD"
  unless Hyper-V enlightenments are on (vslop-manager: Settings, System;
  `-hyperv`); Windows 10 is not affected. Snapshots are not possible
  while enlightenments are on. Being investigated.

## [0.6.0] - 2026-12-24

### Added
- Live snapshots while the guest uses 3D (`-gpu3d on`, for example GNOME
  through Mesa's virgl driver): the snapshot holds the guest's GL state and
  its 3D textures and buffers, and a load makes them again, so the desktop
  keeps drawing. Snapshots taken this way load only with 3D on.
- vslop-manager: **Show command line...** (the VM list's right-click
  menu, and "Command line" in the details pane) shows the exact command
  the manager starts the VM with, quoted for Command Prompt or
  PowerShell, with a Copy button; "Expanded" shows the options vm.cfg
  turns into instead of `-config`. Tokens and passwords read `<hidden>`.
- vslop-manager: groups and tags. Settings > General gives a VM a group
  and tags; the list has a Group column, is ordered by group (or by the
  column header clicked) and can show one group or one tag. Kept in the
  VM folder's new `labels.cfg`, so older vslop and manager versions load
  the VM unchanged. `vslop show` and `vslop list --json` show them.
- Disks can be added to a running VM and taken off again: the VM
  window's Devices > Attach disk... / Detach disk, the manager's
  right-click Attach disk... / Detach disk..., or the control port's
  `disk attach FILE` / `disk detach N`. The guest sees a SATA disk
  plugged into a free AHCI port (Linux's and Windows' own drivers handle
  it); the image is a raw one in the VM's folder, and vm.cfg keeps it for
  the next start.
- Bridged networking: `-net bridge,ifname=NAME` (or `-nic`, or a vm.cfg
  `net` line) puts the guest on this computer's LAN as a machine of its
  own, with its own MAC address (stable, from the VM's UUID) and an
  address from the LAN's DHCP server. NAME is a TAP adapter you set up
  once and bridge with your LAN adapter: on Linux a tap device owned by
  your user (no root needed when vslop runs), on Windows a TAP-Windows
  adapter (OpenVPN's tap-windows6 driver). See docs/BRIDGED_NET.md. A
  bridged guest is reachable from the LAN. vslop-manager: the card
  dialog's Network "Bridged" and its adapter name.
- Bandwidth limits per network card: `rate=10M` on a `-net`/`-nic` card
  (or a vm.cfg `net` line) limits it to 10 megabits a second each way;
  `rate-in=` and `rate-out=` limit one direction. Each card has its own
  limit; frames over it wait (up to a fifth of a second's worth) rather
  than being dropped. Works with the NAT, internal networks and bridged
  cards; `stat` shows the counts. vslop-manager's network card dialog has
  "Speed limit in/out" fields.
- An NVMe disk controller: `-hd-bus nvme` (vm.cfg `hd-bus = nvme`;
  vslop-manager: Settings, Storage, "Boot disk controller") puts the hard
  disk on NVMe, which Windows 10/11 and Linux drive with their built-in
  drivers and OVMF boots from. TRIM, write zeroes and flushes reach the
  image; a full or pulled host drive pauses the machine as with SATA;
  machine snapshots include it.

### Fixed
- The Linux guest agent and vslop no longer answer each other's hellos
  in an endless loop (thousands of messages a second, most of a CPU in
  the guest and work for vslop on the host, since 0.5.1). The agent now
  answers only a hello that asks for one, and vslop answers a repeated
  hello at most once a second, so guests still running the 0.5.1 agent
  are calmed too; installing the new guest tools fixes it fully.
- `vslop show NAME` no longer prints a `token=` that manager.cfg's extra
  options hold, in "Extra options" or in "Start command" (`<hidden>`).
- `-host-key win`: Windows+P (and every other Windows+key chord) did
  nothing; the VM window took the Windows key but then asked Windows
  whether it was held, and Windows never knew. The keyboard hook now keeps
  that record itself, and takes the keys pressed while the Windows key is
  held too, so they reach the window in the order they were typed.
  `VSLOP_DEBUG=keys` shows what the hook takes.
- A snapshot load on Windows set the guest's TSC by writing it, which also
  moved its IA32_TSC_ADJUST; a Linux guest then reported "TSC ADJUST
  differs ... Restoring" and its clock jumped. The TSC is now set through
  the partition's TSC offset (the write stays as a fallback where Windows
  has no such register).
- The manager says when a guest's clock could not be set: a "Guest clock"
  row in the details pane ("not set: the guest agent is not allowed to do
  this" and the like), from a new "guest clock: not set: REASON" line in
  the control port's `agent`.
- vslop-manager: the Settings window works on its own copy of the VM;
  it kept a pointer into the VM list, so the list read again while it was
  open (the manager's self-test under Wine did, now and then) could save
  the settings into another VM or crash the manager.

### Known issues
- With `-gpu3d on`, Firefox's GPU renderer (WebRender) still draws no
  text. Until it is fixed: in about:config set
  `gfx.text.subpixel-position.force-disabled = true` (or
  `gfx.webrender.software = true`).

## [0.5.1]

0.5.1 is the first release of the 0.5 series: it also holds everything in
0.5.0 below, which was tagged but never released.

### Added
- `snapshot check` on the control port says whether a snapshot can be taken
  now and, if not, what stands in the way and what to do. vslop-manager's
  Snapshots window asks a running VM, turns Take off and says why before
  it is clicked (for example, while the guest uses the 3D GPU).
- A progress bar while a snapshot is saved or loaded. The VM window (and
  the Linux window) dims the picture and shows "Saving snapshot... 42%" or
  "Loading snapshot... 42%" with a bar that follows the bytes written or
  read, whether the snapshot was asked for from the window, by
  vslop-manager or on the control port. The window's own Save snapshot,
  Load snapshot and Save state now work on a separate thread, so the
  window keeps painting meanwhile; until they finish, closing the window,
  pausing, resetting or turning the VM off waits. vslop-manager's
  Snapshots window shows what vslop is doing and a moving bar while it
  takes, restores or deletes a snapshot.
- The VM window's Machine > Load snapshot, for a VM started from its folder
  (vslop-manager, `-config`), lists that VM's snapshots by name, newest
  first, instead of opening a file dialog; snapshots taken powered off
  (disks only) are shown but cannot be picked. With `-snapdir` the file
  dialog stays.
- docs/GPU3D_SNAPSHOTS.md: how snapshots will hold the host GPU's state with
  `-gpu3d on` (record and replay), and the options weighed against it.

### Fixed
- vslop-manager could save a vm.cfg it then refused to open: a disk
  whose file name is close to 1 KB, with options, read fine but was
  written back as `disk = OPTIONS,file=NAME`, longer than the reader
  took. The reader now limits the file name, not the whole line, so
  every disk line it writes opens again.
- A snapshot save (the control port's `snapshot save`, a disk snapshot
  of a running VM, Save state, the window's menu) was often refused with
  "the guest agent is in the middle of a message": the agent talks every
  few seconds, and a pause stopped the guest half way through. The save
  now lets the guest run a moment, at most a second, to finish the
  message; a file transfer is still refused.
- After a snapshot load, a virtio device (a virtio-net card, virtio-blk
  disk and the others) could stop interrupting the guest for good: the
  guest no longer received anything on that card. It depended on how many
  packets came in between the save and the load, so it happened only now
  and then.

## [0.5.0]

Tagged (v0.5.0) but not released: its release build's tests failed on two
bugs that 0.5.1 fixes (a snapshot save refused while the guest agent was in
the middle of a message, and a virtio device that could stop interrupting
the guest after a snapshot load). Use 0.5.1, which has all of this.

### Added
- A pulled or disconnected drive no longer kills the VM. When the drive
  holding a disk image goes away, the guest's reads and writes to it are
  held and the machine pauses ("the drive holding X is not answering").
  Plug the drive back in and vslop opens the image again by its path and
  the machine goes on by itself; the guest sees no error. It waits until
  the image reads again (a BitLocker drive is back before it is unlocked),
  and a different file found at that path is not used. vslop.exe and
  vslop-manager.exe keep their whole program in memory, so they run on
  when the drive they were started from is pulled (USB disks included,
  not only drives Windows calls removable), and a crash of either now
  leaves a line in `%LOCALAPPDATA%\vslop\crash.log`.
- A paused VM's window is shaded dark with a large pause mark and "Click
  the mark or press HOST+P to resume" (or, when a disk's drive is gone,
  "Plug the drive back in"), so a pause is not mistaken for a hang; a
  click on the mark resumes.
- More host keys: `-host-key win` (the Windows key: the window takes it
  before Windows does while it has the focus; Win+P does not pause the VM
  yet in 0.5, fixed in 0.6.0) and
  `-host-key ralt+rshift` (AltGr and Right Shift held together; each alone
  still types in the guest). Host+W and Input > Send the Windows key give
  the guest a Windows key. `rshift` gets a warning: a capital letter typed
  with it runs a shortcut.
- Linux guest tools: a clock service (`vslop-clock.service`, a root copy
  of the agent run as `vslop-agent --clock-service`, installed by
  `install.sh` where systemd runs; `--no-clock` skips it). It moves the
  guest's clock on after the VM stood still (a pause, the host asleep, a
  snapshot load), measured against the RTC, also with no one logged in,
  and sets the host's time for the desktop agent when it is within 3 s
  of the RTC. No port, no network, only the right to set the clock.
- Changing the CD while the VM runs: the VM window's Devices > Insert
  Guest Tools CD and Eject CD, and the control port's `cdrom`, `cdrom
  insert tools|FILE.iso` and `cdrom eject`. The guest sees the change as
  from a real drive (unit attention, media events, "no medium"). Needs a
  CD drive from the start (`-cdrom` or `-guest-tools`).
- vslop-manager: **Pause** / **Resume** for the selected running VM, on
  the toolbar and in the VM list's right-click menu (the control port's
  `pause`/`resume`); the list shows "paused", also for a pause made in
  the VM window.

### Fixed
- The RTC's alarm rang only when every field was "don't care", so a
  Linux guest never got an RTC interrupt (`/proc/interrupts`: rtc0 0) and
  `hwclock --hctosys` timed out waiting for the clock tick: Linux runs
  /dev/rtc's update interrupts on the alarm. The alarm now compares the
  hours, minutes and seconds (BCD or binary, 12 h with the PM bit, which
  the hour register now also shows), and rings for a second a late poll
  skipped.
- The guest's clock after the host slept: vslop also sends the host's
  time when a guest agent connects (a restarted agent fixed nothing
  before), when the Windows host reports it woke, and measures a host
  clock jump against a clock that stops during sleep.

## [0.4.3]

### Added
- The VM window's host key can be another key than Right Ctrl, for
  laptops without one: `-host-key ralt|rshift|menu|scrolllock|lctrl|lalt`
  (vm.cfg `host-key`; vslop-manager: Settings > General > "Host key"). The
  menu, the mouse release and every Host+key shortcut move to it, and the
  title, the menu bar and Help > Keyboard shortcuts name it. Both the
  Windows and the Linux window.
- Live snapshots while the guest uses a shared folder (`-share`). Before,
  a snapshot was refused once the guest's virtiofs driver was active. The
  snapshot now holds the guest's view of each share: which files and
  folders it knows, and which it has open. Loading it opens those files
  again by name (never truncating or creating them), so the restored
  guest reads and writes on through the descriptors it had. The share's
  files themselves stay the host's: a snapshot does not hold them, and a
  file gone by then answers the guest with an error. Still refused: a
  file the guest holds open after it was deleted or replaced, which
  cannot be opened again by name. A vslop older than 0.4.3 refuses such a
  snapshot; snapshots taken with no share in use are unchanged.
- vslop-manager: a "3D acceleration" checkbox in Settings > Display
  (`gpu3d = on`).

### Fixed
- `-gpu3d on` works: the guest's OpenGL now runs on the host GPU. In 0.4.2
  it never started - virglrenderer refused vslop's start-up call, and the
  Vulkan (Venus) path it aimed at cannot run in virglrenderer 1.3.0 outside
  its separate render server, nor without mapping the GPU's memory into the
  guest. 3D is now virglrenderer's OpenGL renderer, which Mesa's virgl
  driver in any Linux guest uses (no Vulkan in the guest): vslop makes the
  OpenGL context itself (WGL on Windows, EGL on Linux) and runs the
  renderer on a thread of its own. The device now takes 3D buffers (vertex
  and index data), hands a 3D resource's memory to the renderer, accepts
  the screen flushes Linux sends, and answers the 1408-byte VIRGL2 capset.
  The control port's `stat` shows whether the guest uses 3D. The GPU
  driver needs what the sandbox forbids, so with `-gpu3d on` the sandbox
  runs lite (SECURITY.md "3D GPU"), and `-profile secure` refuses `-gpu3d`.
  Linux builds get the renderer from tools/build_virgl_linux.sh.
  Ubuntu's login screen and GNOME (Xorg with glamor) draw through it, the
  pointer included, on Windows with an Intel UHD 620. To get there: the
  screen's 2D buffers are made in the renderer too (Xorg draws on them
  with GL), every GL context shares one group (the guest's contexts use
  each other's buffers), and the contexts are core-profile ones, as on
  QEMU. A snapshot of a guest that uses only 2D with `-gpu3d on` works;
  one with a 3D context is refused (the host GPU's state cannot be
  saved). Diagnostics: `VSLOP_GPU3D_DEBUG=1` prints the host driver's GL
  errors, and `VSLOP_GPU3D_SHADERS=FILE` writes the shaders the guest
  sends (docs/USAGE.md).
  Known issue: Firefox's GPU renderer (WebRender) draws no text in such a
  guest. Set `gfx.text.subpixel-position.force-disabled` to `true` in
  about:config, or use the software renderer (`gfx.webrender.software` =
  `true`).
- A single firmware image with its own variable store (`-bios OVMF.fd`)
  without `-bios-vars` now gets an emulated flash chip, kept in memory for
  the run. Before, vslop mapped such an image as plain memory, so OVMF found
  no flash and kept its variables in memory that a reset clears. The OVMF
  bundled since 0.4.1 has no way around that, so a Linux guest whose boot
  entry was missing looped before GRUB: shim's fallback created the entry,
  reset the machine, and the entry was gone. Older OVMF builds hid the
  problem by saving the variables to `\NvVars` on the guest's EFI
  partition. Without `-bios-vars` the variables are still lost when vslop
  exits; give the VM a `-bios-vars` file to keep them. Snapshots taken
  without `-bios-vars` by older versions still load.
- The NAT (`-net user`) now looks up the host's DNS server again every 5 s
  while the guest runs. A guest started while the host was offline, or a
  host that moved to another network with a different resolver, gets DNS
  back without a restart. Connections that broke during the outage have to
  be opened again by the guest's programs.
- `vslop -compact` shows how far the scan of a raw or VDI disk has got,
  and how far a VDI's block move has got.
- The manager's toolbar wraps onto a second row when the window is too
  narrow for all its buttons, instead of hiding the last ones.

## [0.4.2]

### Added
- `-gpu3d [on|off]` (vm.cfg `gpu3d = on`; off by default): 3D acceleration for
  `-vga virtio` - the guest's Vulkan (the virtio-gpu Venus capset) runs on
  the host GPU through virglrenderer, first on the Windows/WHP host (WHP
  offers third-party hypervisors no GPU passthrough, so the GPU is
  emulated, as VirtualBox does on WHP). The device side (capsets, contexts,
  3D resources, transfers, submits, 3D scanout) is in, and the Windows
  release build links virglrenderer (cross-built for MinGW by
  tools/build_mingw_virgl.sh; virglrenderer loads the host's vulkan-1.dll at
  run time), so `-gpu3d on` renders on the host GPU there. A build without
  virglrenderer (or Linux/KVM for now) offers no 3D capset and refuses 3D
  commands; machine snapshots are refused while a 3D context is active.

## [0.4.1]

### Added
- Release archives include `vslop-tools.iso` beside vslop for offline
  attachment with `-guest-tools`. The standalone ISO has the same contents.
- Release archives include pinned OVMF UEFI firmware. The Windows manager
  finds the bundled firmware in **New...**, can initialize Secure Boot from
  the provided template, and gives each VM a private UEFI variable store.
  Existing VMs keep their configured firmware, variable stores and TPM state.

## [0.4.0]

### Added
- tools/vslop_mgr.py (the bench's instance manager) takes `-usbdev BUSID`
  and `-usbdev usbip:127.0.0.1[:PORT],busid=BUSID`: this host's USB/IP
  server only, at most 4 devices. (`-bios-vars` it has taken since 2026-12-18.)
- virtio-rng (`-rng [on|off]`, vm.cfg `rng = off`; **on by default**, also
  under `-profile secure`): random bytes from the host's random source
  for the guest's kernel at PCI 00:18.0 (1AF4:1044), so a fresh guest's
  keys never come from a weak pool. At most 64 KB per doorbell, 1 MB/s on
  average; a failing host source gives nothing (the request waits).
  Snapshots get a section for it; a machine snapshot taken by 0.3 or
  older loads as before, the new device starting as at power-on. The guest tools disc installs viorng for Windows
  guests.
- Network modes `-net user,restrict=hostonly` (the guest reaches this
  computer's 127.0.0.1 through 10.0.2.2 and DNS, nothing else) and
  `restrict=isolated` (nothing at all: DHCP, and DNS answered by the NAT
  itself with "no such name"), per card, in vm.cfg `net` lines and in
  vslop-manager's card dialog (a Network drop-down instead of the "Block
  the local network" tick box).
- Packet capture: `-net user,capture=FILE[,capture-max=MB]` writes every
  frame a card sends and receives into a pcap file for Wireshark (made
  0600 / this user only, links never followed, at most 1024 MB by
  default, frames dropped and counted rather than slowing the guest);
  control port `capture start [CARD] [NAME]` / `capture stop [CARD]`,
  `stat` shows the counts.
- DNS control per network card: `dns-hosts=FILE` (a hosts file the NAT
  answers from: names, `*.example.com` wildcards, `block name`;
  `dns reload` on the control port reads it again), `dns=sinkhole:IP`
  (every other name gets IP), `redirect=IP:PORT-HOSTPORT` (the guest's
  TCP and UDP to IP:PORT go to this computer's 127.0.0.1:HOSTPORT, also
  on an isolated card), and `dns-log[=FILE]` (every query with its
  answer and source in a text file, `dns log` and `stat` on the control
  port). In vm.cfg `net` lines and in vslop-manager's network card
  dialog (log, hosts file copied into the VM's folder, sinkhole).
- `vslop set NAME KEY=VALUE ...`: change a powered-off library VM's
  vm.cfg from a command line, as `VBoxManage modifyvm` and `Set-VM` do;
  every key of the VM format, checked as the manager's Settings check it
  and then by vslop's own option table (a refusal names the reason and
  changes nothing); an empty value removes a key; the first value of a
  repeating key (`disk`, `net`, `share`, `usb-device`, `usbdev`) replaces
  its lines, further ones add; `--list` shows every key with its value.
  Refused while the VM runs.
- `vslop clone NAME NEWNAME`: a new library VM from a powered-off one;
  its disks copied as they are now (through its snapshots, flat, sparse;
  VDI stays VDI with a new UUID), a new TPM, SMBIOS UUID and MAC
  addresses (`--keep-mac` keeps the MACs), UEFI variables copied, made in a temporary folder renamed at the end, the
  space checked first.
- `vslop clone NAME NEWNAME --linked SNAPSHOT`, and the manager's Clone...
  "Linked clone" tick box: a clone that copies no disk; its disks are
  differencing images on that snapshot of the source, which the source
  then keeps (delete and restore of it refused, naming the clone) for as
  long as the clone exists.
- `mac=XX:XX:XX:XX:XX:XX` on `-net`, `-nic` and a VM file's `net` line:
  the card's MAC address.
- Save state: `vslop stop NAME --save` and the control port's
  `savestate` keep the running state with the disks (a live snapshot
  "Saved state") and switch off; the next start resumes from it and
  removes it; `vslop list` shows such a VM as `saved`.
- vslop-manager: a right-click menu on the VM list with Save state and
  power off, Clone... (progress, Cancel), and the `saved` state in the
  list; Settings > Storage > Size... makes a disk larger. The VM window:
  Machine > Save state and power off, and Save state in its close dialog.
- `vslop -resize IMAGE SIZE`: a disk image made larger (never smaller):
  raw as a sparse file, a dynamic VDI with its block map grown in place
  or with its first blocks moved, crash-safe; refused with snapshots, for
  fixed-size VDIs and while in use.
- Guest agent protocol 2 (`vslop-agent 2` on the guest tools disc): the
  guest's network addresses are shown as "Guest IP" in vslop-manager's
  details pane and by `vslop show NAME` (control port `agent ip`); Shut
  down (manager, `vslop stop NAME`, control port `shutdown`, a service
  stop) asks the guest agent first and presses the ACPI power button only
  when the agent is missing, refuses or does not answer, or 30 s after
  it agreed; the guest's clock is set to the host's after a snapshot is
  loaded, a resume or host sleep, and by `agent time-sync`. The guest's
  answers are checked and count only for a request the host made
  (SECURITY.md "Guest agent"). An agent from the 0.3 disc keeps the
  clipboard and files; vslop says "update the guest tools" for the rest.
- **Hyper-V enlightenments** for Windows guests: `-hyperv [on|off|LIST]`
  (vm.cfg `hyperv = on`; vslop-manager Settings > System, "Hyper-V
  enlightenments (faster Windows guests)"). The guest then uses the
  hypervisor's paravirtual reference clock, synthetic interrupt controller
  and timers, hypercall page and frequency MSRs instead of emulated timers.
  Off by default. `on` gives everything this Windows (Windows 11 or Server
  2022 and later) or this KVM offers and leaves the rest out with a note;
  a list such as `relaxed,vpindex,time,synic,stimer,frequencies` gives
  exactly those or refuses to start. Features: relaxed, vpindex, runtime,
  time, synic, stimer, stimer-direct, frequencies, vapic, ipi, tlbflush,
  idle; those from synic on (except frequencies) need the APIC. A snapshot
  cannot be saved while it is on. Details and the measurement plan:
  docs/HYPERV_ENLIGHTENMENTS.md; `tools/hyperv_bench.ps1` measures a
  Windows guest with and without it.
- Internal networks between VMs: `-net internal=NAME` / `-nic
  internal=NAME` (with `model=`, `mac=` and `capture=`; vm.cfg `net =
  internal=NAME`; vslop-manager's card dialog: Network "Internal
  network" and its name) puts a card on a
  virtual switch shared by every VM of this user that names the same
  network; the guests reach each other and nothing else (no NAT, no DHCP:
  static addresses such as 192.168.200.0/24). No admin rights or drivers:
  loopback UDP with every frame encrypted and authenticated, at most 16
  cards per network, jumbo frames up to 9018 bytes; `stat` and
  `capture=` work on these cards.
- Formats frozen (docs/ROADMAP_1.0.md 0.4): vm.cfg, snapshots.cfg and
  linked-clones.cfg, machine snapshot and state files, the TPM state, the
  UEFI variable store, the command-line options and the control port are
  documented as stable, with what later versions keep and what they may
  add (docs/VM_FORMAT.md "Stable since 0.4", docs/CONTROL_API.md,
  docs/GUEST_AGENT.md, docs/USAGE.md "Which options are stable": stable
  and experimental options). Files that vslop 0.2 and 0.3 wrote load
  unchanged.
- docs/CONTROL_API.md: the control port as an API reference - transport,
  login, framing, every command with its arguments, replies and the
  release that added it, and the versioning rule. New command `version`:
  `OK vslop 0.4.0 api 1`.
- linked-clones.cfg starts with `format = 1`; a higher format is refused
  as written by a newer vslop (files without the line read as before).

### Changed
- `make test-changed` and CI's pull-request plan: a new fuzz target
  (its harness, seeds, its name and case line in tests/fuzz/build.sh and
  tests/test_fuzz_repro.sh) runs only that target; a change to the
  scripts' shared parts still runs every target.
- `-noapic` with `-bios` (a UEFI firmware) is refused: without the APIC
  vslop gives no ACPI tables, and the firmware's guest had no PCI
  interrupt routing it could use (a Linux guest's virtio-net got no
  DHCP lease). `-noapic` with the built-in BIOS or `-kernel` routes PCI
  interrupts through the PIC (IRQ 10/11, `$PIR`); virtio-net now shown to
  work there too.
- The control port's `shutdown [SECONDS]` tries the guest agent before
  the power button; `shutdown button [SECONDS]` keeps the button alone.

### Fixed
- Starting a VM imported in place with a `.vbox` disk works again.
  The saved-state check used to reject it even on a cold start.
  VirtualBox still manages that disk's snapshots.
- vslop-manager's Snapshots window, for a VM still running from an older
  vslop (no control pipe): the line under the tree says "This VM was
  started by an older vslop: power it off and start it again from this
  manager to take live snapshots" and Take and Restore are off, where a
  live Take used to fail with no clear reason. `vslop snapshot NAME
  take|restore` says the same.
- `vslop -snapshot ""` (an empty VM folder, as vslop-manager could pass)
  never ended on Windows: the refusal went through `die()`, whose message
  box nobody saw while the manager ran the command hidden. An empty or
  missing VM folder is now refused with a message and exit status 1, and
  every `vslop -snapshot` refusal is printed (through `term_filter()`)
  instead of `die()`.
- `-hda` (or a writable `-drive`) on a disk that another VM's disk
  snapshot froze (a disk imported in place, outside its VM folder) only
  warned "READ-ONLY", and the guest then got write errors. vslop now
  looks for the VM in the manager's library whose `snapshots.cfg` froze
  it and refuses at start: "DISK belongs to a snapshot of VM X: start that
  VM, or restore or delete its snapshot". `-drive DISK,ro` still works.

### Security
- A VM file's `audio = wav:FILE` must name a file inside the VM's folder
  (no absolute path, no `..`); vslop refuses the file otherwise. Before,
  a vm.cfg from someone else could make vslop empty and overwrite any file
  of the user's (SEC-014). `-audio wav:FILE` on the command line is
  unchanged; vslop-manager's import writes the file's name only.
- The VM window's **Devices > USB devices** (Windows): attach and detach
  of devices that are already shared, by bus ID ("Attach a shared
  device..." / "Detach a device..."; `vslop usb NAME list` shows the bus
  IDs). The result shows in the title bar, a failure in a message box.
  Sharing a device and installing usbipd-win are **not** done from the VM
  window or `vslop usb` - the sandboxed VM process cannot start programs,
  so there is no helper process (option B): those menus only print the
  manual steps. Sharing and installing happen in **vslop-manager**
  (Settings > USB devices: Share runs `usbipd bind --busid ID` as
  administrator, Windows asks too; Install runs `winget install --exact
  --id dorssel.usbipd-win` in a console window of its own; Manual install
  opens the releases page with the steps; Check again needs no restart).
  vslop itself never downloads or runs an installer.
- `vslop usb NAME [list | attach DEV | detach DEV]`: the same from a
  terminal (DEV a bus ID or VID:PID). Attaching a device that is not
  shared yet is refused with the manual share steps.
- `-config FILE` (src/core/vslop_config.c): the allocations for a value
  read from the file now refuse any length above CFG_MAX_LINE (4096) out
  right instead of trusting it - the lexer already bounds every line to
  that, and the check now sits at the allocation too, so a file can never
  size a malloc (CodeQL cpp/uncontrolled-allocation-size). No valid file
  changes meaning; tests/test_config.c covers the limit from both sides.

### Fixed
- The docs named usbipd-win's licence as MIT; it is GPL-3.0. The install
  command is now `winget install --exact --id dorssel.usbipd-win`.
- tests/fuzz: the corpus file `tests/fuzz/corpus/dnshosts/nul` is renamed
  `nul-in-name` - `nul` is a reserved device name and a Windows checkout
  of the repository failed on it.
- Build: `src/net/net_inet.c` no longer builds a member file's path with
  snprintf into one member of the same struct while reading another
  (gcc `-Werror=restrict` refused it); the path is built in a local
  buffer and copied over after the length check.
- tests/fuzz/fuzz_virtio_rng.c: the harness no longer assumed the used
  ring's head was a chain it posted with the current avail index; op 9
  can forge the avail index, so a crashing input aborted on a memory-safe
  device. It now walks the descriptor chain at the used head and checks
  right after each doorbell - and request buffers are kept above the
  descriptor/avail/used rings (BUF_LO), so a doorbell's DMA cannot rewrite
  them and the table is stable across the doorbell; without that, a buffer
  over the rings made the check misread the chain (PR #26's fuzz run found
  exactly that). The crashing inputs are kept as
  tests/fuzz/repro/virtio_rng-forged-avail and
  tests/fuzz/repro/virtio_rng-buffer-over-rings.

## [0.3.0] - 2026-12-20

Snapshots and USB devices: live snapshots of a running VM with its disks,
webcams and other isochronous USB devices over USB/IP, host USB devices
chosen in the manager, and a Captures window.

### Added
- vslop-manager: a **Captures** window (toolbar button) lists the
  selected VM's screenshots and recordings (its capture folder) with
  thumbnails, kind, date and size, newest first, and opens, renames
  (the extension stays; a taken name is refused) and deletes them (to the
  Recycle Bin), or shows one in Explorer. Names from the folder are
  treated as untrusted (SECURITY.md "Screenshots and recording").
- Live snapshots: on a VM started from its folder (`-config`, as the
  manager starts it) `snapshot save/load NAME` hold the disks together
  with the running state - disk snapshots (snapshots.cfg) with a state
  file `Snapshots/{UUID}.state` each.
- The manager's Snapshots window and `vslop snapshot NAME take|restore`
  work on a running VM: it takes or restores its disks with its running
  state and runs on (control port `snapshot take|restore`). Deleting a
  snapshot still needs the VM powered off.
- Host USB devices: webcams and other isochronous IN devices over USB/IP
  (`-usbdev`). vslop keeps the camera's transfers requested from
  usbipd-win ahead of the guest and queues what comes back (up to about
  256 ms), so a briefly busy guest loses no frames; `stat` (and `usb`)
  count every packet dropped, by reason. Isochronous OUT (USB speakers)
  is not supported yet.
- vm.cfg `usb-device = VID:PID[,serial=S][,server=127.0.0.1[:PORT]]`: a
  host USB device named by its vendor and product ID (and serial), not by
  the bus ID that changes with the port; vslop-manager and `vslop start
  NAME` pass it as `-usbdev` with the bus ID it has at that start. vm.cfg's
  `usbdev` lines are read into the same list. The VirtualBox import turns
  an active USB device filter with one exact VID:PID into such a line
  (docs/VM_FORMAT.md). On Windows the bus ID comes from `usbipd state`
  (usbipd-win 2.2.0 or later; usbipd.exe from its install folder or an
  absolute PATH entry, never the current folder, 10 s and 256 KB at
  most), on Linux from the USB/IP server's device list; a device not
  plugged in, not shared, in use or ambiguous is left out with a note.
- vslop-manager: Settings > USB devices - this computer's USB devices from
  usbipd-win (how to install it when it is missing), Add to this VM,
  Remove, Share (runs `usbipd bind --busid ID` as administrator after
  asking), Attach now / Detach now while the VM
  runs.

### Changed
- Machine snapshots (`snapshot save/load` on the control port) have no
  4 GB RAM limit any more: the file is written and read in pieces, and a
  file larger than the machine's snapshot can be is refused before it is
  read.
- Machine snapshots hold virtio-net cards (the default card), extra cards
  (`-nic`) and extra drives (`-drive`), which they refused before.
- A machine snapshot made by vslop 0.2 no longer loads on a machine with a
  virtio-net card, `-nic` cards or `-drive` extras: 0.2 did not save
  them. The refusal says so; take a new snapshot.
- Machine snapshots no longer copy the guest's RAM in memory: a save
  writes it from guest memory and a load reads it into guest memory
  after the rest of the file was checked, so the host needs no extra
  memory for it. A read that fails part-way through the RAM leaves the
  machine stopped as crashed (reset it).

### Fixed
- vslop-manager's update dialog showed an empty notes box for every real
  release: notes longer than 2047 characters (0.2.1's are 6690) did not fit
  the text helper's buffer, and Windows then converts nothing.

### Security
- The TPM's state file (`-tpm`, or the default DISK.tpm) is written at
  most once a second, at once before a snapshot, and at exit, instead of in
  full (with an fsync) after every NV write a guest makes: a guest looping
  NV writes could otherwise wear the host's SSD (SEC-013). If vslop itself
  crashes, the file can miss the last second of TPM changes.

## [0.2.1] - 2026-12-19

Security release: fixes for 24 of the 25 findings of the independent 0.2.0
audit (docs/audit/0.2.0/, website: docs/audit.html) and two from the CodeQL
triage, each with a regression test. Open: AUD-06, release signing (the
Windows programs are not yet Authenticode-signed; check SHA256SUMS and the
build attestation, docs/RELEASING.md "Checking downloaded files").

### Changed
- Development: every change now reaches `bootstrap` through a pull
  request that the owner merges, with signed commits and the CI and
  CodeQL checks required (docs/AGENT_HANDOFF.md "Branches and pull
  requests"). A new CI job, the CodeQL gate, fails on any open Critical or
  High code-scanning alert, and a release checks the same before it tags
  (`tools/codeql_gate.sh`).
- The agent instructions were rewritten with security rules first
  (AGENTS.md, docs/CODING.md section 2, docs/REVIEW_PLAN.md section 0),
  from the audit's lessons (docs/audit/0.2.0/11_lessons.md).
- The website has an Audit page (docs/audit.html) with every finding and
  its state.

### Security
- vslop-agent (Linux guest): the `--clip file:` backend creates its
  clipboard file 0600 and new (no link followed, no file someone else
  put there written into) (CQL-35, GitHub CodeQL triage,
  docs/audit/0.2.0/codeql-triage.md).
- Disk snapshots on Linux set an image's read-only flag through one open
  file instead of stat + chmod by name (CQL-63).
- USB/IP passthrough (`-usbdev`): a hostile USB/IP server could make vslop
  write into a freed transfer buffer by answering a transfer twice (AUD-01,
  High); a stale reply could complete another transfer, and a failed attach
  could close another connection's socket (AUD-17). IN data now goes
  through the receiver's own buffer; an attach in progress shows as
  "attaching" (docs/audit/0.2.0/, SECURITY.md).
- vslop-manager makes every VM folder in the library private when it
  scans it and before each start (also `vslop start NAME`), and refuses
  to start a VM whose folder another user owns or whose access list
  cannot be made private (AUD-07, found by the 0.2.0 audit,
  docs/audit/0.2.0/).
- vslop-manager's TCP control fallback (VMs an older manager started)
  sends the token only to the VM's own process and checks vslop's exact
  greeting (AUD-16).
- vslop-manager reads service.grants strictly when removing a service and
  leaves none behind when installing fails (AUD-20, part).
- A VM folder can no longer steer vslop to files outside it (SECURITY.md
  AUD-02, AUD-03; found by the 0.2.0 audit, docs/audit/0.2.0/):
  snapshots.cfg names only vslop's own `Snapshots/{UUID}.vdi` images and
  raw bases that are its disk lines, and every file it names must be in
  the VM folder (links followed) or one of vm.cfg's disks; an image found
  by a VDI header's parent UUID must be its ancestor in the list. A
  `.vbox` found near an image is followed only inside its folder; a
  `.vbox` given as the disk must have its current (written) disk in its
  folder - else vslop says to pass that disk itself.
- vslop-manager's VirtualBox import marks disks outside the `.vbox`'s
  folder and asks before using them (AUD-15).
- `tools/build_ovmf.sh` pins EDK2 by commit, not only by tag; the search
  for a VM's `.vbox` reads at most 64 MB of `.vbox` files (AUD-20, part).
- virtio-fs, virtio-gpu and virtio-net transmit do a bounded amount of work
  per doorbell (16 MB, 32 MB and 4 MB) and finish the rest from the
  machine's poll, so a guest can no longer hold the device lock for
  seconds with one queue full of large requests; a virtio-fs READDIR
  offset ahead of the handle walks forward instead of from the start, at
  most 1M entries (AUD-04, AUD-05, AUD-08; SECURITY.md).
- The Linux sandbox keeps every path it is given (no 48-path limit; vslop
  stops rather than drop one), gives `-tpm`/`-bios-vars`' folder no read
  access, and refuses `bind()` after start-up on every Landlock ABI
  (`-net user,nohost` tests addresses with `connect()`) (AUD-23).
- NAT: a TCP segment that could not be sent for want of the guest's MAC
  is no longer counted as sent; UDP and ping are served only from the
  guest's DHCP address (0.0.0.0 for DHCP itself) (AUD-24).
- VDI images: header fields and block-map entries are written explicitly
  little-endian, the reopen for writing compares the whole header, and
  every local socket (`pipe:`) is removed at exit, not only the first 4
  (AUD-25).
- `-m` above 16 TiB (2^24 MB) is refused instead of wrapping `mb << 20` (AUD-14, 0.2.0 audit)
- `-serial tcp:` on a non-loopback address without `,token=` is now refused at option-parse time, as `-vnc` already did (AUD-09, 0.2.0 audit)
- VNC auth fails closed when the OS RNG fails, instead of a clock-derived DES challenge (AUD-21, 0.2.0 audit)
- `-vnc` without `,password=` is refused while `-net user,host` is on (the guest reaches 127.0.0.1 as 10.0.2.2 and would get the keyboard and screen); a passwordless loopback `-vnc` now prints a warning (AUD-10, 0.2.0 audit)
- a non-loopback `-control` listener caps the unauthenticated window (3 s), caps unauthenticated connections, and rate-limits wrong tokens per source address (new `host_peer_addr()` in the host contract) (AUD-11, 0.2.0 audit)
- `vslop_ctl.py gdb-proxy` accepts a literal loopback IP only (`ipaddress.ip_address(h).is_loopback`), so a name like `127.evil.com` can no longer make the tokenless relay bind a public address (AUD-12, 0.2.0 audit)

## [0.2.0] - 2026-12-19

### Added
- `vslop list|show|start|stop|open|snapshot NAME`: vslop-manager's VMs from
  a command line, as VBoxManage does it (docs/USAGE.md "vslop commands"):
  NAME is the VM's name in any case or its folder; `list --json`; `start`
  runs the manager's own command line (`-attach`, `-control pipe:`) so the
  manager shows and controls the VM, with `--headless` and `-- OPTIONS`;
  `stop` presses the power button and waits, `--force` switches off; the
  library from `--library`, `VSLOP_LIBRARY` or the manager's Preferences.
  Double-clicking vslop.exe opens vslop-manager.exe. A bare word as the
  first argument is now a command (`vslop disk.img` as a floppy is gone:
  `-fda disk.img`). The manager re-reads which VMs run when its window is
  activated.
- vslop-manager: Import > **vslop command line**: paste a command (or open
  a .bat/.cmd) and it becomes a VM. vslop.exe checks every option itself
  (new `vslop -check-args OPTIONS...`: the same table a run uses, nothing
  started); errors, options of one run that are left out (-control,
  -serial, -record, -keys...), missing files and changed defaults are
  listed; `images:`/`disks:` (vslop_mgr.py's names) are asked for; the
  vm.cfg and the exact command the manager will run are shown before
  importing. The disks are used where they are, moved into the VM's
  folder (same drive, not in use) or copied; TPM state and UEFI vars
  follow them.
- Releases from GitHub Actions (docs/RELEASING.md): a `vX.Y.Z` or
  `vX.Y.Z-rcN` tag - pushed, or made by Actions > Release > Run workflow
  for the owner without git - builds every file from clean checkouts
  (vslop.exe with the TPM and the MSVC build, vslop-manager.exe, the
  guest agents, the Linux vslop built on Ubuntu 24.04, the guest tools
  disc), checks versions and hardening, packages zips, a tarball and
  `SHA256SUMS` with the licence texts, attests every file and makes a
  draft release; the owner publishes it. A hook for Authenticode signing
  (not set up). Every push to `bootstrap` that passes the Linux tests and
  the Windows build replaces the "Development build" pre-release (tag
  `dev`). `tools/release_tool.py`, `tests/test_release_tool.sh`.
- vslop-manager checks for updates (Preferences > Updates; asks at the
  first start, off until answered): once a day or with **Check now**, it
  asks api.github.com over HTTPS for the releases of the chosen channel -
  Stable (default), Release candidates, or Development builds (with a
  warning) - and shows a newer version's notes with Open release page,
  Later and Skip this version. Nothing is downloaded or installed; a
  failed check is a note in the status line. A strict JSON reader with a
  size limit (`src/manager_update_core.h`), `tests/test_update.sh`, fuzz
  target `update`.
- Disk snapshots of a powered-off VM: `vslop -snapshot VM
  list|take|restore|delete|repair` and a Snapshots window in
  vslop-manager (tree, details, Take, Restore with "keep the current
  state", Delete; off while the VM runs). Overlays are VirtualBox
  differencing `.vdi` files in the VM's `Snapshots` folder, the list is
  the new `snapshots.cfg`, vm.cfg is not changed. Every operation is
  ordered to survive a crash; delete merges and checks free space first.
- Host USB devices in the guest over USB/IP: `-usbdev ID` (or
  `usbip:HOST[:PORT],busid=ID`, up to 4, vm.cfg `usbdev`), control port
  `usb`, `usb list`, `usb attach ID`, `usb detach ID`. On Windows the
  server is usbipd-win (`winget install usbipd`, then `usbipd bind
  --busid ID` once as administrator). Control, bulk and interrupt
  transfers, USB 2 and USB 3 devices, hot-plug; no isochronous transfers;
  snapshots refused while a device is attached. The xHCI completes such
  transfers asynchronously. docs/USB_PASSTHROUGH.md.
- vslop-manager's new look: a toolbar with its own drawn icons, the VM list
  with a tile per guest type and a state dot, a details pane; Settings in
  pages (General, System, Display, Storage, Network, Shared folders,
  Sound, Security, Remote display) with lists for disks (add, create,
  CD, controller, read-only), network cards (up to 4, model, host
  access, internet only) and shared folders (folder picker, name,
  read-only, uid/gid); VNC and the UEFI variable store in Settings. The
  manager writes VM format 2. Import from VirtualBox now takes every
  disk and DVD, the cards and shared folders, uses the disks where they
  are or copies them (only when they fit with 2 GB to spare), and lists
  what it could not take over. A second VM on any writable disk of a
  running one is refused. Pictures of every page under Wine:
  `build/manager-shots/` (tests/test_manager.sh).
- `-vnc [ADDR:]PORT[,password=FILE]`: the VM's screen, keyboard and mouse
  over VNC (RFB 3.8, Raw and Hextile, DesktopSize, scan-code key events),
  for any VNC viewer; 127.0.0.1 unless an address and a password are both
  given; VNC's password check is weak (docs/USAGE.md "VNC", SECURITY.md).
  `-config` key `vnc`; `-profile secure` allows loopback only; fuzz
  target `vnc`.
- `-drive FILE[,bus=ide|ahci|virtio][,media=disk|cdrom][,ro]`: up to 8
  disks and CDs on AHCI, IDE and up to 3 virtio-blk devices; serial
  numbers count up per drive.
- `-nic user[,host][,restrict=internet][,model=...]`: up to 4 network
  cards, each with its own NAT and network (10.0.3.x for the second).
- VM format 2 (docs/VM_FORMAT.md): `format = 2` in `vm.cfg`, repeatable
  `disk` and `net` lines, `note`, `icon`; format 1 files still load.
  Fuzz target `config`.
- A program icon (`tools/make_icon.py`, original design, GPL like the
  rest): vslop.exe and vslop-manager.exe, their windows, the tray icon;
  the website's favicon.
- `-mem-pages small|large|auto`: guest RAM in large (2 MB) host pages,
  off by default. Linux: transparent huge pages (`MADV_HUGEPAGE`, no
  privilege). Windows: `MEM_LARGE_PAGES`, which needs the "Lock pages in
  memory" right; when it is missing (or memory is too fragmented) vslop
  explains why and what an administrator does once, then stops - or, in
  the window, asks whether to continue with normal pages; `auto` falls
  back with a note. `stat` has a `memory:` line; config `mem-pages`,
  vslop_mgr.py, vslop-manager Settings "Large RAM pages" with a "Why?"
  button. `tools/memlat` (`make memlat`): a memory latency benchmark to
  tell whether address translation is what makes a guest slow.
- The VM window (Windows) has a menu bar: Machine (Pause, Reset..., Press
  the power button, Power off..., Save/Load snapshot, Close), Input (Send
  Ctrl+Alt+Del, Type the clipboard's text, typing layout, Release the
  mouse), Devices (Send files to the guest, Open received files), View
  (Full screen, Fit, Save a screenshot), Help (Keyboard shortcuts, Project
  website, About: version, build date, features, licence, the
  AI-development note). Reset and Power off ask first, Cancel the default.
- The host key, Right Ctrl, in the Windows and the Linux (SDL) window:
  alone it releases the mouse; with R reset (asks; SDL: press twice within
  5 s), P pause, H power button, Q close, Del Ctrl+Alt+Del, V type the
  clipboard, K typing layout, F full screen, A fit, E screenshot, T
  snapshot, Home the menu (docs/USAGE.md "The VM window").
- Builds say which commit they are: `vslop -version` shows `0.1.0
  (v0.1.0-N-gHASH[-dirty])` (counted from the commit that set the number
  while there is no tag) and a third line `built: DATE`; vslop.exe and
  vslop-manager.exe carry a VERSIONINFO resource (Explorer: Properties >
  Details) with the same values. `tools/version_info.sh` / build.bat write
  `build/gen/vslop_build.h`.
- Screenshots and recording: the control port's `screenshot [NAME]`
  (a PNG in the capture folder; the answer is its path) and `record
  start [NAME] [fps=N] [size=WxH]` / `record stop` / `record status`;
  `-record FILE[,fps=N][,size=WxH]` from the start; `-capture-dir DIR`
  (`capture-dir` in `-config`; default `screenshots` next to the config
  file, else Windows `Pictures\vslop`, Linux the working folder). The
  screen in every display mode, scaled into the size fixed at the start,
  plus `-audio`'s sound, from threads that never hold up the guest
  (dropped pictures are counted). Windows: MP4 (H.264 + AAC) through Media
  Foundation, loaded at run time, AVI if that fails; both builds: AVI
  (Motion JPEG + PCM, vslop's own encoder). Files are never overwritten,
  owner-only, and finished on stop, exit, power-off, a full drive or
  under 512 MB free. The VM window (Windows and SDL): View > Save a
  screenshot (Right Ctrl+E, now into the capture folder) and Start /
  Stop recording (Right Ctrl+C), "[REC]" in the title; vslop-manager:
  Screenshot and Record buttons; `stat` has a `record:` line.
- `-audio [host|none|wav:FILE]`: an Intel HD Audio sound card (00:1B.0)
  with a line-out codec, for Linux's snd-hda-intel and Windows' own
  driver; the sound goes to the host's speakers (Windows waveOut; Linux
  ALSA when built with its headers), nowhere, or a WAV file. Off by
  default, refused by `-profile secure`; in `-config` (`audio`),
  vslop-manager Settings ("Sound card (HD Audio)") and vslop_mgr.py;
  `stat` has an `audio:` line; snapshot section HDA0.
- `vslop -version` prints a second line, `features: tpm sdl`, naming what
  the build was linked with (`tpm`: libtpms; `sdl`: the Linux window);
  tests ask it through `tests/vslop_features.sh` and skip TPM parts on a
  build without libtpms (test_tpm_ppi_linux.sh ran and failed there,
  test_sandbox.sh failed).
- The process sandbox, always on (no option: `-sandbox` is refused, by
  vslop_mgr.py too; a `sandbox = ...` line in an older `-config` file is
  ignored with a one-line note): the
  vslop process restricts itself once the guest runs. Linux: no new
  privileges, Landlock (files only beneath what the options named, no TCP
  listening), a seccomp-bpf allow-list (no exec, no executable memory,
  KVM ioctls only); the log mode (`VSLOP_DEBUG=sandbox` logs instead of
  stopping) only in a developer build, `make SANDBOX_DEBUG=1`. With the
  Linux SDL window or `-audio host` only "no new privileges" applies.
  Windows: a job object (no child processes), process mitigation policies,
  token privileges removed. `stat` shows what applied;
  `VSLOP_DEBUG=escapetest` tries an escape (docs/REVIEW_PLAN.md WP-H).
- `-hd-bus ide|ahci|virtio`: the hard disk on a virtio-blk device
  (00:07.0, 1AF4:1042) with flush, discard, write-zeroes and the disk-full
  pause; in `-config`, vslop-manager Settings and vslop_mgr.py. The guest
  tools disc carries virtio-win's viostor driver (install.ps1 `-NoDisk`
  skips it). Snapshot section VBK0.
- `-share TAG=DIR,reserve=MB`: the guest's writes to a shared folder fail
  with "no space" while the host drive has less than MB free; vslop_mgr.py
  passes it (MB a whole number).
- vslop-manager Settings: "On a crash" (`-on-crash`) and "virtio keyboard
  and tablet" (`-virtio-input`).
- `-share ...,uid=N,gid=N`: the guest user a share's entries belong to
  on a Windows host (vslop_mgr.py and `-config` pass them).
- vslop_mgr.py: `--allow ADDR[,ADDR]` source allowlist (default loopback
  and the listen address; others refused before anything is read),
  `--max-clients`, `--max-input-kb`, `--max-builds-mb`, `--min-free-mb`;
  login within 10 s in all, uploads 2 at once and at 1 MB/s or better.
  Same protocol: older clients work unchanged.

### Changed
- CI tests each change in full once instead of on every push of every
  branch (owner, 2026-12-19; docs/CI_RUNNER.md): a pull request into
  `bootstrap` runs the builds and the tests that cover its files
  (`tools/test_changed.py --ci-plan`; the whole suite when it touches the
  files everything is built on, or the CI itself) and fuzzes only its
  changed targets; a merge into `bootstrap` runs the builds and a smoke
  test; the whole suite runs nightly when `bootstrap` moved, and a release
  runs it on its commit before it makes the tag or builds anything. Pushes to other
  branches run nothing. The nightly fuzzing now includes the `snaptree`
  and `usbip` targets, which were missing from its list.
- vslop-manager is titled **VirtualSlop VM Manager** (window, dialogs,
  file description); the program files keep their names.
- **Licence: GPL-3.0-or-later** (owner, 2026-12-19; was GPL-2.0-or-later).
  The programs built with the TPM were already GPLv3 as a whole (OpenSSL
  3 is Apache-2.0); now the source says so too. Apache-2.0 code may be
  used; GPL-2.0-only code may not. Earlier commits keep their terms.
- The VM window's menu bar (Windows) is hidden until asked for: Right
  Ctrl pressed and let go alone shows it and opens it for the keyboard
  (as Alt in Explorer); Esc, a command, a click into the picture or the
  tap again hides it. The picture keeps its size (the window grows by the
  bar's height meanwhile). The title says "Right Ctrl: menu" for the
  first seconds. `-menu always` (vm.cfg `menu = always`, manager
  Settings > General "Always show the VM window's menu bar") keeps the
  bar shown. In full screen the tap opens the menus as a pop-up.
- Every key in the VM window goes to the guest except the host key: F11
  no longer resets (it was too easy to hit: Windows setup and browsers use
  it), F12 no longer releases the mouse, Ctrl+Shift+V and Ctrl+Shift+K are
  the guest's (Right Ctrl+V and Right Ctrl+K do their old jobs). The title
  is `NAME - vslop` plus the state (Paused, CRASHED, mouse captured), no
  longer a list of keys; the title bar's own menu lost the items the menu
  bar now has. The window's crashed state resets with Machine > Reset or
  Right Ctrl+R.
- **New defaults (owner, 2026-12-19); what to do on existing VMs:**
  - **`-rtc utc` is the default** (was local time). **Windows guests need
    `-rtc local`** (`rtc = local` in vm.cfg) or their clock is off by the
    host's UTC offset - add it to every existing Windows VM, or set
    RealTimeIsUniversal in the guest (docs/USAGE.md "Defaults"). vslop-manager
    writes `rtc = local` into new Windows 11 VMs and VMs imported from
    VirtualBox with a TPM; vslop_mgr.py forces nothing. For an existing VM,
    tick Settings > System > "Hardware clock in local time".
  - vslop-manager's **Stop asks first** ("Turn ... off now?", No by
    default): it pulls the plug; Shut down lets the guest close itself.
  - **`-kbd fi` is the default** (was us): text typed through Right Ctrl+V (Ctrl+Shift+V before)
    and the control port's `keys` uses the Finnish/Swedish layout. `-kbd
    us` for a US guest. (`-keys` on the Linux build is unchanged: US.)
  - **Nested virtualization stays off by default** (owner, 2026-12-19,
    after briefly making it the default): only `-nested` / `-nested on`
    (`nested = on`, vslop-manager's "Nested virtualization" box) turns it
    on, because a Windows 11 guest that sees VT-x/AMD-V turns on VBS /
    Memory integrity by itself and then runs Hyper-V inside the guest:
    slower, and snapshots cannot be saved. New: `-nested off` (`nested =
    off`) is accepted, also under `-profile secure` (which still refuses
    `-nested [on]`); the last word wins. The control port's `snapshot save`
    is refused while a CPU has VMX (CR4.VMXE) or SVM (EFER.SVME) on, since
    the state of a hypervisor in the guest is not saved
    (`tests/test_defaults_linux.sh`).
  - **The guest agent's port is on by default** (virtio-serial 00:06.0,
    before: only with `-agent` or `-guest-tools`); `-agent off` (`agent =
    off`), `-noagent` still works; the last of them wins. `-profile secure`
    unchanged (only with `-agent`); `-agent-clip`/`-agent-files` defaults
    unchanged (both). Snapshots saved before this do not load into a VM
    that now has the port (device mismatch): `-agent off` for those.
  - **A default TPM with `-bios` and `-hda`**: without `-tpm` the state is
    kept in the disk's name + `.tpm` (`win11.img.tpm`, `DEV.vbox.tpm`),
    created owner-only. `-tpm none` (`tpm = none`) for none. Not for a
    read-only disk or `-vbox-snapshot` (a note), not under `-profile
    secure`, and a build without libtpms only notes it. A UEFI VM that had
    no TPM now gets one, and its snapshots taken without one do not load.
    vslop-manager shows the default in Settings (unticking writes `tpm =
    none`); vslop_mgr.py checks the default file like a `-tpm FILE` and
    passes `-tpm none` where that path would not be allowed.
  - `-config`: `nested = off` and `agent = off` mean `-nested off` / `-agent
    off` (they used to drop the line); `tpm = none` is the word, not a file.
    vslop-manager writes `nested = on` for a ticked box and nothing when
    unticked; a vm.cfg without a nested line is off.
- Documentation: README.md is now an overview (features with where each
  has run, requirements, quick start, roadmap, contributing, security,
  licence) with a note that the project is developed by AI; the option
  reference and detailed sections moved unchanged to docs/USAGE.md. The
  website's landing page was rewritten the same way.
- Secure Boot is now run on Windows/WHP (docs only): Ubuntu's non-SMM
  `OVMF_CODE_4M.fd` with `-bios-vars-from OVMF_VARS_4M.ms.fd` boots
  Ubuntu 24.04.1's live ISO and an installed Windows 11 with Secure Boot
  on; exact command lines in docs/USAGE.md "UEFI variables and Secure Boot".
- `tools/build_ovmf.sh` runs (it stopped at `edksetup.sh` under `set -u`)
  and defaults `PYTHON_COMMAND` to python3; `tests/test_uefi_flash.sh`
  takes `OVMF_CODE=`, `OVMF_VARS=` and `OVMF_NO_SHELL=1` to test another
  firmware build.
- `-noapic`: PCI devices get interrupts (PIRQ A-D on IRQ 10/11,
  level-triggered through the PIIX ELCR, interrupt lines set, a `$PIR`
  table); before, they had none.
- The windows, `-screenshot` and the control port's `screen` show at
  most the top-left 8192x8192 of a larger virtio-gpu scanout (R3-8).
- Windows: the `-tpm` state file gets an owner-only access list (SYSTEM,
  Administrators, the user, `-attach-owner`); a file vslop replaces keeps
  its own list. vslop-manager makes each VM's folder owner-only (vm.cfg
  holds the control token), keeping grants set on the folder itself.
- One command-line parser for both programs (`src/core/options.c`): every
  option also takes the `--opt` spelling on both (before: Linux, all but a
  few; Windows, only `--version`); the help lists the shared options once,
  in the same order and layout on both. Same options, values and messages.
  `VSLOP_LOG=error|warn|note|debug` sets which of vslop's messages are
  shown (default: all, as before).
- TPM commands run on a worker thread, off the device lock: RSA key
  generation no longer stops the other CPUs or the window (SEC-006).
- AHCI: a register write runs at most 4 MB of commands itself; larger ones
  run on a worker thread that lets go of the device lock every 4 MB
  (SEC-006 family); per-port buffers.
- e1000e: one transmit doorbell walks at most 1024 descriptors / 4 MB;
  the rest of the ring continues on the next poll, in order (SEC-006).
- Shared folders and the user-mode network share one budget of host file
  descriptors (ENFILE / refused connections past it).
- Shared folders on a Windows host: names differing only in ASCII case are
  one file to the guest too.
- Shared folders on a Windows host (R3-7): entries no longer show as
  0777/0666 for everyone; one owner (the user that mounted the share, or
  the new `,uid=N`/`,gid=N`), folders 0755, files 0644 (0444 read-only),
  no write bits on a `,ro` share; `chown` to that owner is a no-op.

### Fixed
- Tests that typed into a guest before its prompt was there
  (test_power_button, test_uefi_flash) wait for the prompt (`-waitfor`).
- The release packages carry `bootdemo.img`, which the README's quick
  start runs, and `vslbench.img`, the benchmark floppy (bench/README.md).
- Linux build: `-timeout` could fail to end a run (a test guest ran 27
  minutes past `-timeout 90`, its CPU 0 loop never back at the check). A
  watchdog thread now ends such a run 10 s after the timeout with exit
  code 3 and says where the loop was (5 s after it, it wakes CPU 0 once
  and reports that too); `VSLOP_DEBUG=loop` prints its line every second.
- tests/test_virtio_gpu_linux.sh typed its keys whenever the boot paused
  for 2 s, which on a loaded machine could be before the shell was up
  (garbled command, then a 90 s timeout); it now waits for the prompt and
  runs vslop under coreutils `timeout` as a second limit.

## [0.1.0] - 2026-12-18

The first numbered version: the project as it stood when releases began,
about 245 commits after the first import on 2026-12-15. Not every item has
run everywhere: some Windows-only parts (the close dialog, `-service`,
`-attach`, vslop-manager) have run only under Wine, and the MSVC build is
compiled by CI only. AGENTS.md says for each feature where it has run. The
date is the day of the version number; the tag is made by the owner
(docs/RELEASING.md).

### Added
- The machine: one module per device under `src/`, shared by the Windows
  (WHP) and Linux (KVM) programs; one or more CPUs (`-smp`), RAM of any
  size (`-m`, above 4 GB too).
- Built-in BIOS (floppy, hard disk, El Torito CD, keyboard, mouse, video;
  BIOS calls answered inside the guest where possible); boots DOS
  (FreeDOS installs and runs, WHP) and GRUB.
- UEFI with OVMF (`-bios`), persistent UEFI variables as a flash chip
  (`-bios-vars`, `-bios-vars-from`), Secure Boot with Microsoft's keys
  (KVM; the flash on WHP).
- Direct Linux boot (`-kernel`, `-initrd`, `-append`).
- Devices: PIC/PIT, CMOS/RTC, i8042 (PS/2 keyboard and mouse), COM1, PCI
  (i440FX/PIIX3), IDE (ATA + ATAPI, PIO and DMA), AHCI (NCQ, MSI), local
  and I/O APIC, ACPI (power button, S5), SMBIOS, fw_cfg, std-VGA and
  virtio-vga (2D, resizable), xHCI with a USB tablet and keyboard,
  e1000e and virtio-net (the default) behind a user-mode NAT
  (`-net user`, `,nohost`), virtio-fs shared folders (`-share`),
  virtio-serial guest agent (clipboard and file transfer, `-agent`), TPM
  2.0 over libtpms (`-tpm`, PPI 1.3).
- Guests: Windows 11 23H2 installs and runs on WHP (TPM check passed,
  2 cores); Ubuntu 24.04 desktop live, Alpine and VirtualBox Linux disks
  run.
- Disks: raw images (sparse `-create`), VirtualBox `.vdi` images and
  `.vbox` snapshot chains, TRIM, `-compact`; a host write failure (full
  drive) pauses the VM instead of reaching the guest (`-werror`,
  `-disk-reserve`).
- Snapshots of a running machine (`snapshot save/load` on the control
  port; RAM under 4 GB).
- Control port (`-control`): keys, mouse, screenshots, registers, memory,
  pause/resume, power button, snapshots; a GDB stub through it; COM1 over
  TCP (`-serial tcp:`).
- Windows programs: the VM window (close dialog, notification-area icon,
  `-display none`, `-attach`, `-service`) and `vslop-manager.exe` (VM
  library, settings, start/stop, import from VirtualBox, services).
  Linux: SDL2 window (`-display sdl`) or the terminal.
- Config files (`-config`), nested virtualization (`-nested`), guest
  tools disc (`-guest-tools`), the instance manager for test guests
  (`tools/vslop_mgr.py`).
- Tests (`make test`), fuzz targets for every guest-facing parser
  (`make fuzz`), CI builds on Linux and with MSVC.
- Release basics: this changelog, a version number (`-version`; in the
  help text, the window titles and vslop-manager's title; builds from a
  git checkout add the commit), docs/RELEASING.md, and an independent
  review of guest-facing code (docs/REVIEW_POLICY.md,
  .github/CODEOWNERS).

### Security
- Hardened builds (docs/CODING.md 6): stack canaries, FORTIFY, PIE, full
  RELRO, non-executable stack and CET markers on Linux; 64-bit ASLR, DEP
  and stack canaries in the MinGW builds; `/sdl /GS /guard:cf` and
  `/DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /CETCOMPAT` in build.bat's MSVC
  build. `tools/check_hardening.py` and `tests/test_hardening.sh` check
  the result; `make HARDEN=0` builds without.
- Pinned downloads with SHA-256 checks: the guest tools disc
  (`tools/guest-tools.lock`) and `tools/fetch_sdl2.sh`.
- Three security reviews (SECURITY.md); all guest memory access goes
  through `src/core/guest_mem.h`. vslop is not a security boundary yet:
  see the warning at the top of README.md.

[Unreleased]: https://github.com/c0nfund0/VirtualSlop/compare/v0.6.5...HEAD
[0.6.5]: https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.6.5
[0.6.4]: https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.6.4
[0.6.3]: https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.6.3
[0.6.2]: https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.6.2
[0.6.1]: https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.6.1
[0.6.0]: https://github.com/c0nfund0/VirtualSlop/pull/47
[0.5.1]: https://github.com/c0nfund0/VirtualSlop/pull/46
[0.5.0]: https://github.com/c0nfund0/VirtualSlop/pull/45
[0.4.1]: https://github.com/c0nfund0/VirtualSlop/pull/35
[0.4.0]: https://github.com/c0nfund0/VirtualSlop/pull/29
[0.3.0]: https://github.com/c0nfund0/VirtualSlop/compare/v0.2.1...v0.3.0
[0.2.1]: https://github.com/c0nfund0/VirtualSlop/compare/v0.2.0...v0.2.1
[0.2.0]: https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.2.0
[0.1.0]: https://github.com/c0nfund0/VirtualSlop/releases/tag/v0.1.0
