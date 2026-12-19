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
  never run on WHP or with usbipd-win.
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
- Networking: port forwarding into the guest; a host-only network and an
  internal network between VMs; an isolated mode with packet capture.
- The `-noapic` gap closed (PCI interrupts routed without the APIC) or the
  mode removed.
- Formats frozen: `vm.cfg`, snapshot files, TPM and UEFI variable state,
  the command-line options and the control-port protocol are reviewed
  once more and documented as stable; every later change must load the
  old form.

Done when: the threat model and review are published in SECURITY.md with
no open Critical or High findings; a guest's web server is reachable from
the host through a port forward and two VMs reach each other on an
internal network, on Windows; the format documents carry a "stable since
0.4" line and tests load files written by 0.2 and 0.3.

## 0.5 - everything on Windows, signed, installed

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
  explain and fix what the guest scripts show as slow.

Guest list: Windows 11 (install from ISO, Secure Boot, TPM), Windows 10,
Ubuntu, Fedora, Debian, Alpine, FreeDOS.

Done when: AGENTS.md's "Never run on WHP" column is empty for every
feature shipped in 0.5; the guest list passes on an AMD and an Intel host;
a fresh Windows user installs from the release page and runs a Windows 11
VM without a command line.

## 1.0-rc and 1.0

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

## Not in 1.0

Said openly so nobody waits for them: 3D acceleration in the guest, macOS
hosts, live migration between hosts, and disk formats other than raw
images and VirtualBox `.vdi` (qcow2, vhdx).
