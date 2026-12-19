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
[Roadmap](docs/ROADMAP.md) ·
[Security](SECURITY.md)

> [!NOTE]
> **This project is developed entirely by AI.** The code, tests and
> documentation are written by Claude, an Anthropic model, working as coding
> agents. How it is tested: every change runs `make test` - unit tests,
> fuzz reproducers and real Linux guests under KVM - while it is developed
> and again in CI (the covering tests on each pull request, the whole suite
> nightly and before each release). Windows builds then go to a Windows host
> with the Windows Hypervisor Platform, where a test-bench agent starts vslop
> instances directly through a small instance manager
> ([`tools/vslop_mgr.py`](tools/vslop_mgr.py)), boots the planned guests
> (Windows 11, Ubuntu, Linux kernels), drives them over vslop's control and
> serial ports, and records each result in
> [docs/BENCH_REPORTS.md](docs/BENCH_REPORTS.md). No human has reviewed the
> code line by line. vslop is young (version 0.2): test it before you trust
> it with data you care about, and read [Security](#security) before running
> guests you do not trust.

## Why

To replace VirtualBox on Windows. VirtualBox brings its own hypervisor,
which runs poorly once the Windows hypervisor is active, and keeping that off
is increasingly impractical: WSL2, Docker Desktop and Windows security
features all turn it on. vslop is built on the Windows hypervisor instead,
so there is nothing to conflict with, and it needs no kernel driver of its
own. It supports VirtualBox VM disks and snapshots.

<p align="center">
  <img src="docs/assets/vslop-ubuntu-desktop.png" width="720"
       alt="vslop's window on Windows showing the Ubuntu 24.04 desktop">
  <br><sub>Ubuntu 24.04 in vslop on Windows: UEFI, virtio-gpu display, USB tablet and
  keyboard, 4 CPUs (2026-12-19).</sub>
</p>

## Features

What has run, and where. "Windows host" means run on Windows with the
Windows Hypervisor Platform (by the test bench); "Linux host"
means run on Linux/KVM, mostly by the automated tests. The full table, with
what has never run, is in [AGENTS.md](AGENTS.md) ("Current state") and
[docs/STATE.md](docs/STATE.md).

| Feature | Windows host | Linux host |
|---|---|---|
| **Windows 11** (23H2): setup's hardware check passes with no bypasses; installs and runs on 2 CPUs | yes | - |
| **Linux**: Ubuntu 24.04 desktop live ISO through UEFI; a kernel started directly (`-kernel`) | yes | yes |
| **UEFI** (OVMF), ACPI, SMBIOS; a built-in BIOS for DOS and old boot loaders | yes | yes |
| **Secure Boot** with Microsoft's keys and a persistent variable store (`-bios-vars`) | yes | yes |
| **TPM 2.0** (libtpms) with the physical presence interface | yes | yes |
| **Several CPUs** (`-smp N`), local and I/O APIC | yes | yes |
| **Disks**: AHCI (SATA), IDE, virtio-blk, up to 8 disks and CDs (`-drive`); raw images and VirtualBox `.vdi`/`.vbox` with snapshots; TRIM; a full host drive pauses the VM instead of corrupting the disk | yes | yes |
| **Network**: built-in NAT with virtio-net or Intel e1000e, up to 4 cards (`-nic`), no admin rights; the guest cannot reach the host unless allowed | yes | yes |
| **Display**: standard VGA and virtio-gpu, resizable | yes | yes |
| **USB 3** tablet and keyboard (the mouse without capture) | yes | yes |
| **Shared folders** (virtio-fs) with Linux and Windows guests | yes | yes |
| **Guest agent** (clipboard, file transfer) and a guest tools disc with the drivers | yes | yes |
| **Nested virtualization**: KVM inside a Linux guest | yes (AMD) | - |
| **Snapshots** of a running machine (`snapshot save/load`) | Linux guests | yes |
| **Disk snapshots** of a stopped VM: take, restore, delete (`vslop -snapshot`, the VM manager) | yes | yes |
| **Host USB devices** in the guest over USB/IP ([usbipd-win](https://github.com/dorssel/usbipd-win), `-usbdev`) | not yet | yes |
| **VNC** (`-vnc`): the screen, keyboard and mouse from any VNC viewer; loopback unless a password is set | yes | yes |
| **Control port** for scripting (keys, screenshots, registers, memory) and a **GDB stub** | yes | yes |
| **Process sandbox**, always on: vslop restricts its own process once the guest runs | yes | yes |
| **HD Audio** sound card (`-audio`) | yes | yes |
| **Screenshots and recording** of the screen with sound: MP4 (H.264 + AAC) on Windows, AVI (MJPEG + PCM) everywhere; window menu, VM manager, control port | yes (MP4) | yes (AVI) |
| **VM manager window** (`vslop-manager.exe`): create, configure, start and stop VMs; import VirtualBox VMs and vslop command lines; update check | yes | - |
| **`vslop list/start/stop NAME`**: the manager's VMs from a command line | yes | yes |
| Secure device profile (`-profile secure`), virtio-input | not yet | yes |

How vslop compares with the other ways to run a VM on Windows:
[comparison](https://c0nfund0.github.io/VirtualSlop/compare.html).

## Requirements

- **Windows 10 or 11, 64-bit,** with the **Windows Hypervisor Platform**
  feature, on an x86-64 CPU with hardware virtualization (Intel VT-x or
  AMD-V) turned on in the firmware settings. Nested virtualization needs
  Windows 11 on AMD or Windows 10+ on Intel.
- **UEFI firmware** for Windows 11 and modern Linux ISOs: OVMF, e.g. from
  Ubuntu's `ovmf` package (`OVMF.fd`; for Secure Boot `OVMF_CODE_4M.fd` and
  `OVMF_VARS_4M.ms.fd`). DOS and old boot loaders run on the built-in BIOS.
- **Linux build** (optional, mainly for development): gcc, make and access
  to `/dev/kvm`; SDL2 for a window.

## Quick start

**1. Enable the hypervisor platform** (Administrator PowerShell), then reboot:

    Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All

**2. Get vslop.** Download `vslop-VERSION-windows-x64.zip` from the
[latest release](https://github.com/c0nfund0/VirtualSlop/releases/latest)
and unpack it into a folder of its own: `vslop.exe`, `vslop-manager.exe`
and `vslop-agent.exe` (the guest agent), `bootdemo.img` (a test floppy), `vslbench.img` (a benchmark floppy: `vslop
-fda vslbench.img` runs eight short tests and prints a table, see
[bench/README.md](bench/README.md)) and the licences. The programs
are not code-signed yet, so Windows SmartScreen may warn on the first
start ("More info", "Run anyway"). Or build from source: `build.bat` from an "x64
Native Tools Command Prompt" (Visual Studio with the Windows SDK) or with
MinGW-w64 `gcc` on the PATH. On Linux, `make` also cross-compiles
`build/vslop.exe` and `build/vslop-manager.exe` when MinGW-w64 is
installed. Windows 11 needs a build with the TPM: `vslop -version` lists
`tpm` among its features.

**3. Check that it runs:**

    vslop -fda bootdemo.img

A window opens and prints "vslop test OK". The host key is Right Ctrl:
tapped alone it shows the menu bar (Machine, Input, Devices, View, Help;
hidden otherwise, `-menu always` keeps it) and releases a captured mouse;
with a letter it runs a command (Right Ctrl+R resets, after asking). Every
other key goes to the guest.

**Install Windows 11.** Make a 64 GB disk image (sparse: it takes only what
is written), then start setup with UEFI and a TPM. The TPM's state is kept
in a file of its own; keep it with the disk:

    vslop -create win11.img 65536
    vslop -bios OVMF.fd -hda win11.img -cdrom Win11_23H2.iso -tpm win11.tpm -rtc local ^
          -m 8192 -smp 2 -usb -net user,model=e1000e

Press a key when the firmware asks to boot from the CD. Afterwards, start
it the same way without `-cdrom`. To turn **Secure Boot** on, switch to
the split firmware and a variable store with Microsoft's keys (vslop
creates `win11.vars` from the template on the first run):

    vslop -bios OVMF_CODE_4M.fd -bios-vars win11.vars -bios-vars-from OVMF_VARS_4M.ms.fd ^
          -hda win11.img -tpm win11.tpm -rtc local -m 8192 -smp 2 -usb -net user,model=e1000e

**Boot a Linux live ISO:**

    vslop -bios OVMF.fd -cdrom ubuntu-24.04.1-desktop-amd64.iso -m 4096 -smp 2 -usb -net user

**Use an existing VirtualBox VM** (shut it down in VirtualBox first, and
never run it in both at once): `vslop -bios OVMF.fd -hda MyVM.vbox ...`.

**Prefer a window to command lines?** `vslop-manager.exe` creates,
configures (disks, network cards, shared folders, VNC), starts and stops
VMs, each a folder with a `vm.cfg` that `vslop -config vm.cfg` reads too,
takes disk snapshots, and imports VirtualBox VMs and pasted vslop
command lines, using their disks where they are or copying them.
Double-clicking `vslop.exe` opens it, and
`vslop list`, `vslop start NAME`, `vslop stop NAME` reach the same VMs from
a command line ([vslop commands](docs/USAGE.md#vslop-commands)).

<p align="center">
  <img src="docs/assets/vslop-manager.png" width="640"
       alt="The VirtualSlop VM Manager window on Windows with a Linux VM running">
  <br><sub>The VM manager on Windows (0.2.0, 2026-12-19).</sub>
</p>

The [user guide](docs/USAGE.md) covers every option; the website's
[step-by-step guide](https://c0nfund0.github.io/VirtualSlop/guide.html)
walks through common tasks (a local account in Windows setup, drivers,
shared folders, the guest's clock).

## Documentation

| | |
|---|---|
| [docs/USAGE.md](docs/USAGE.md) | User guide and option reference: the window, the VM manager, config files, disks, network, Secure Boot, shared folders, guest tools, background VMs, remote control, debugging |
| [Website](https://c0nfund0.github.io/VirtualSlop/) | Overview, step-by-step guide, progress, how virtualization works, comparison |
| [CHANGELOG.md](CHANGELOG.md) | Changes in each version; [docs/RELEASING.md](docs/RELEASING.md): how a release is made |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | How vslop is built |
| [docs/ROADMAP_1.0.md](docs/ROADMAP_1.0.md) | The releases from 0.2 to 1.0 |
| [docs/ROADMAP.md](docs/ROADMAP.md) | The staged plan with acceptance tests |
| [docs/STATE.md](docs/STATE.md) | Each feature's state in detail: tests, Windows runs, what never ran |
| [docs/GUEST_AGENT.md](docs/GUEST_AGENT.md) | The guest agent |
| [docs/USB_PASSTHROUGH.md](docs/USB_PASSTHROUGH.md) | Host USB devices in the guest |
| [SECURITY.md](SECURITY.md) | Security reviews and their findings |

## Roadmap

Done: the path to Windows 11 (UEFI, ACPI, AHCI, USB, network, several
CPUs, TPM 2.0, Secure Boot), and with 0.2 the VM manager, the VM window's
menu bar and host key, screenshots and recording, VNC, disk snapshots,
command-line import and the `vslop` commands, all run on Windows.

Next, release by release ([docs/ROADMAP_1.0.md](docs/ROADMAP_1.0.md)):

- **0.3**: live snapshots (disk and running state together) and host USB
  devices chosen in the VM manager, run on Windows.
- **0.4**: hardening for untrusted guests (Stage S), port forwarding and
  host-only networks, frozen file formats.
- **0.5**: everything run on Windows (Intel hosts too) and on an automatic
  Windows test bench; signed programs and an installer.
- **1.0**: release candidates and soak tests.
- **Linux release** (on hold): a Linux VM manager with the same look as
  the Windows one, and `.deb`/`.rpm` packages.

Details and acceptance tests: [docs/ROADMAP.md](docs/ROADMAP.md) and the
website's [progress page](https://c0nfund0.github.io/VirtualSlop/progress.html).

## Contributing

Bug reports are welcome as
[GitHub issues](https://github.com/c0nfund0/VirtualSlop/issues): say which
vslop (`vslop -version`), the host (Windows version, CPU), the guest, the
full command line or `vm.cfg`, and what vslop printed.

The code is written by AI agents, and the repository is organised for
them: [AGENTS.md](AGENTS.md) has the working rules and the current state,
[docs/CODING.md](docs/CODING.md) the coding guidelines, and
[docs/AGENT_HANDOFF.md](docs/AGENT_HANDOFF.md) how changes are tested on
the Windows bench. To build and test on Linux:

    make            # everything into build/
    make test       # all checks; each skips itself when what it needs is missing

`make test-changed` runs only the tests that cover what you changed. Every
source file carries an `SPDX-License-Identifier: GPL-3.0-or-later` line.

## Security

A virtual machine is a security boundary. vslop's guest-facing code has
been through three AI-run security reviews and is fuzzed in CI, and vslop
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

### The text-mode font

Text mode is drawn with an embedded 8x16 bitmap font, `src/dev/font_vga16.h`,
generated by `tools/make_font.py` from the "VGA" 8x16 console fonts of
Debian/Ubuntu's console-setup package (`FullGreek-VGA16.psf.gz`, with four
accented letters from `Lat15-VGA16` and `Uni2-VGA16`). Those are built from
`u_vga16.bdf`, Copyright (c) 2000, 2001 Dmitry Bolkhovityanov, under an
MIT/X11-style permissive licence (full text in `src/dev/font_vga16.h`),
which is compatible with the GPL; its notice is kept in the
generated file.
