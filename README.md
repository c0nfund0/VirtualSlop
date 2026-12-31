# VirtualSlop

**A small PC virtual machine for Windows, built on the Windows Hypervisor
Platform.** The program is `vslop`. It runs Windows 11 and Linux guests,
with UEFI, Secure Boot, a TPM 2.0 and virtio devices. The same machine also
builds for Linux on KVM.

[![Linux tests](https://github.com/c0nfund0/VirtualSlop/actions/workflows/linux-tests.yml/badge.svg?branch=bootstrap)](https://github.com/c0nfund0/VirtualSlop/actions/workflows/linux-tests.yml)
[![Windows build](https://github.com/c0nfund0/VirtualSlop/actions/workflows/windows-build.yml/badge.svg?branch=bootstrap)](https://github.com/c0nfund0/VirtualSlop/actions/workflows/windows-build.yml)
[![Fuzz](https://github.com/c0nfund0/VirtualSlop/actions/workflows/fuzz.yml/badge.svg?branch=bootstrap)](https://github.com/c0nfund0/VirtualSlop/actions/workflows/fuzz.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

[Website](https://c0nfund0.github.io/VirtualSlop/) ·
[User guide](docs/USAGE.md) ·
[Changelog](CHANGELOG.md) ·
[Roadmap](docs/ROADMAP_1.0.md) ·
[Security](SECURITY.md)

> [!NOTE]
> **This project is developed entirely by AI.** The code, tests and
> documentation are written by Claude, an Anthropic model, working as coding
> agents. Every pull request runs, in CI, the tests that cover what it
> changes (unit tests, fuzz reproducers and real Linux guests under KVM);
> the whole `make test` suite runs nightly and before each release, and
> Windows builds are run on a Windows host before each release. No human has reviewed the code line by
> line. vslop is not at 1.0 yet: test it before you trust it with data you
> care about, and read [Security](#security) before running guests you do
> not trust.

## Why

To replace VirtualBox on Windows. VirtualBox brings its own hypervisor,
which runs poorly once the Windows hypervisor is active, and keeping that off
is increasingly impractical: WSL2, Docker Desktop and Windows security
features all turn it on. vslop is built on the Windows hypervisor instead,
so there is nothing to conflict with, and it needs no kernel driver of its
own (only bridged networking uses the TAP-Windows adapter driver). It runs
VirtualBox VM disks and snapshots as they are.

It is one program with no installer: the 0.6.5 Windows zip is 13 MB, and
`vslop.exe`, with 3D and the TPM built in, is 19 MB. It is free and open
source (GPL-3.0-or-later) and runs on every Windows edition, Home
included.

<p align="center">
  <img src="docs/assets/vslop-manager.png" width="640"
       alt="The VirtualSlop VM Manager window on Windows with a Linux VM running">
  <br><sub>The VM manager on Windows.</sub>
</p>

## Features

- **Guests:** Windows 11 (UEFI, Secure Boot, TPM 2.0, no workarounds),
  Linux, DOS and old boot loaders; several CPUs; nested virtualization
  (KVM inside a Linux guest) on Intel and AMD.
- **Storage:** IDE, SATA (AHCI), virtio-blk and NVMe; raw images,
  VirtualBox `.vdi`/`.vbox` with their snapshots, and `.vhd` and `.vhdx`
  (fixed or dynamic, the same file the HCS engine runs); disks added and detached
  while the VM runs; clone and resize.
- **Network:** a built-in NAT (no admin rights, IPv4 and IPv6), restricted
  and isolated modes, internal networks between VMs, DNS control, packet
  capture, bridged networking and per-card bandwidth limits.
- **Display, sound and USB:** VGA and virtio-gpu, 3D for Linux guests on
  the host GPU (`-gpu3d`), HD Audio, screenshots and recording, VNC; USB 3
  tablet and keyboard, host USB devices (webcams too) over USB/IP.
- **Snapshots:** live snapshots of the running machine with its disks
  (also with shared folders and 3D in use), disk snapshots, save state.
- **Guest tools:** shared folders (virtio-fs), a guest agent (clipboard,
  files, guest IP, clean shutdown, clock), a drivers disc bundled with the
  release.
- **VM manager** (Windows): create, configure, start, pause and stop VMs,
  groups and tags, the command line of a VM, VirtualBox import, OVA/OVF
  appliance import and export, background
  VMs and Windows services, an update check; `vslop list/start/stop/set`
  from a command line.
- **Security:** a process sandbox, always on; a secure device profile;
  fuzzing in CI.
- **Control and debugging:** a control port (a stable API), a GDB stub,
  the serial port over TCP.

The full list, with the version each feature arrived in and Windows/Linux
availability, is on the [website](https://c0nfund0.github.io/VirtualSlop/#features).

## Requirements

- **Windows 10 or 11, 64-bit, any edition including Home,** with the
  **Windows Hypervisor Platform** feature, on an x86-64 CPU with hardware virtualization (Intel VT-x or
  AMD-V) turned on in the firmware settings. Nested virtualization needs
  Windows 10 or later on Intel, Windows 11 on AMD.
- **Linux** (optional, mainly for development): gcc, make and access to
  `/dev/kvm`; SDL2 for a window. On Ubuntu and Debian:
  `sudo apt install gcc make pkg-config libsdl2-dev`. The VM manager for
  Linux (after 0.7.0) also needs `libgtk-3-dev`: `make build/vslop-manager`
  ([docs/USAGE.md](docs/USAGE.md) "The VM manager (Linux)").

## Quick start

**1. Enable the hypervisor platform** (Administrator PowerShell), then reboot:

    Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All

**2. Get vslop.** Download `vslop-VERSION-windows-x64.zip` from the
[latest release](https://github.com/c0nfund0/VirtualSlop/releases/latest)
and unpack it into a folder of its own. It holds `vslop.exe`,
`vslop-manager.exe`, the UEFI firmware (OVMF),
`vslop-tools.iso` (the guest tools disc, with the guest agent), `bootdemo.img` (a test
floppy) and `vslbench.img` (a benchmark floppy, [bench/README.md](bench/README.md)). The programs are not code-signed yet, so Windows SmartScreen may
warn on the first start ("More info", "Run anyway").

**3. Create a VM.** Start `vslop-manager.exe` (double-clicking `vslop.exe`
opens it too), press **New...**, choose Windows 11 or Linux, add the
install ISO and press **Start**.

**Or from a command line:** install Windows 11 on a 64 GB disk image with
UEFI and a TPM (press a key when the firmware asks to boot from the CD;
afterwards start it the same way without `-cdrom`), or boot a Linux live
ISO:

    vslop -create win11.img 65536
    vslop -bios OVMF.fd -hda win11.img -cdrom Win11_23H2.iso -tpm win11.tpm -rtc local ^
          -m 8192 -smp 2 -usb -net user,model=e1000e

    vslop -bios OVMF.fd -cdrom ubuntu-24.04.1-desktop-amd64.iso -m 4096 -smp 2 -usb -net user

The [user guide](docs/USAGE.md) covers every option; the website's
[step-by-step guide](https://c0nfund0.github.io/VirtualSlop/guide.html)
walks through common tasks.

<p align="center">
  <img src="docs/assets/vslop-ubuntu-desktop.png" width="720"
       alt="vslop's window on Windows showing the Ubuntu 24.04 desktop">
  <br><sub>Ubuntu 24.04 in vslop on Windows.</sub>
</p>

## Roadmap

- **0.7.0**: import and export OVA/OVF appliances, a disk's snapshots
  combined into one image, 3D for Windows guests, several monitors, a
  microphone, drag and drop and a seamless mode, an always-present CD
  drive, disk tests in the vslbench64 benchmark.
- **1.0.0**: signed programs and an installer, every feature run on
  Windows, a guest list run automatically for each release candidate, a
  finished user guide, published performance figures; release candidates
  and soak tests. From then on VM files, options and scripts keep working.
- **Later**: isolated analysis sessions (1.1), a Linux release with its own
  manager and packages (on hold), and wishes such as port forwarding,
  RDP and passthrough.

Details: [docs/ROADMAP_1.0.md](docs/ROADMAP_1.0.md).

## Documentation

| | |
|---|---|
| [docs/USAGE.md](docs/USAGE.md) | User guide and option reference |
| [Website](https://c0nfund0.github.io/VirtualSlop/) | Overview, feature list, roadmap, step-by-step guide, how virtualization works, comparison |
| [CHANGELOG.md](CHANGELOG.md) | Changes in each version; [docs/RELEASING.md](docs/RELEASING.md): how a release is made |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | How vslop is built |
| [docs/ROADMAP_1.0.md](docs/ROADMAP_1.0.md) | The releases up to 1.0 |
| [docs/CONTROL_API.md](docs/CONTROL_API.md) | The control port as a stable API |
| [docs/GUEST_AGENT.md](docs/GUEST_AGENT.md) | The guest agent |
| [docs/BRIDGED_NET.md](docs/BRIDGED_NET.md) | Bridged networking: setting up the adapter |
| [docs/USB_PASSTHROUGH.md](docs/USB_PASSTHROUGH.md) | Host USB devices in the guest |
| [SECURITY.md](SECURITY.md) | Security reviews and their findings |

## Contributing and building

Bug reports are welcome as
[GitHub issues](https://github.com/c0nfund0/VirtualSlop/issues): say which
vslop (`vslop -version`), the host (Windows version, CPU), the guest, the
full command line or `vm.cfg`, and what vslop printed.

The code is written by AI agents, and the repository is organised for
them: [AGENTS.md](AGENTS.md) has the working rules and the current state,
[docs/CODING.md](docs/CODING.md) the coding guidelines.

**Building.** On Windows, `build.bat` (Visual Studio with the Windows SDK,
or MinGW-w64 `gcc` on the PATH); Windows 11 needs a build with the TPM
(`vslop -version` lists `tpm`). On Linux:

    make            # everything into build/
    make test       # all checks; each skips itself when what it needs is missing

`make test-changed` runs only the tests that cover what you changed. Every
source file carries an `SPDX-License-Identifier: GPL-3.0-or-later` line.

## Security

A virtual machine is a security boundary. vslop's guest-facing code has
been through several AI-run security reviews and is fuzzed in CI, and vslop
sandboxes its own process; the findings, and what is still open, are in
[SECURITY.md](SECURITY.md). It has had no independent human audit: until
it has, do not rely on it to contain malware or other hostile guests.

Report a vulnerability privately through GitHub's
[security advisory form](https://github.com/c0nfund0/VirtualSlop/security/advisories/new),
not in a public issue.

## License

GNU General Public License, version 3 or (at your option) any later version
([LICENSE](LICENSE)); until 2026-12-19 it was version 2 or later, and
releases from before that date stay available under those terms. You may use,
change and redistribute VirtualSlop; if you distribute a modified version or
a program built from it, you must make its source available under the same
licence.

### Licences of linked libraries

The TPM (`-tpm`) is libtpms (https://github.com/stefanberger/libtpms; its
TPM 2.0 code is the TCG reference implementation under the TCG/IBM
BSD-style licence, whose notices must be kept), which uses OpenSSL 3
(Apache License 2.0), which is compatible with GPL version 3.
`tools/fetch_libtpms.sh` (Linux) and `tools/build_mingw_tpm.sh` (Windows:
OpenSSL, libtpms and TRE, a BSD-2-Clause regex library libtpms needs there)
build them from upstream source into `build/third_party/`, and refuse a
download that does not match the versions, URLs and SHA-256 hashes pinned
in `tools/third_party.lock` (libtpms 0.10.3, OpenSSL 3.5.10 LTS, TRE
0.9.0). To update them, see the top of that file.

The Linux window (`-display sdl`) is SDL2 (https://libsdl.org, zlib
licence, compatible with the GPL), linked dynamically and
optional.

### The deflate decoder

Appliance import (`vslop import`, 0.7.0) decodes deflate data with
`src/disk/inflate.c`, written for vslop from RFC 1950-1952. Its code-table
construction and bit-by-bit decoding are adapted from Mark Adler's
`puff.c` (zlib's contrib/puff, version 2.3), under the zlib licence, which
is compatible with the GPL; the altered parts are marked and the notice is
kept in the source file. No zlib library is linked. Appliance export
(`vslop export`) compresses with `src/disk/deflate.c`, vslop's own
encoder (fixed Huffman codes, RFC 1951), written from the RFCs.

### The text-mode font

Text mode is drawn with an embedded 8x16 bitmap font, `src/dev/font_vga16.h`,
generated by `tools/make_font.py` from the "VGA" 8x16 console fonts of
Debian/Ubuntu's console-setup package (`FullGreek-VGA16.psf.gz`, with four
accented letters from `Lat15-VGA16` and `Uni2-VGA16`). Those are built from
`u_vga16.bdf`, Copyright (c) 2000, 2001 Dmitry Bolkhovityanov, under an
MIT/X11-style permissive licence (full text in `src/dev/font_vga16.h`),
which is compatible with the GPL; its notice is kept in the
generated file.
