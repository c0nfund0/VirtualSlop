# VirtualSlop

> [!CAUTION]
> **This is a really dangerous project. Expect it to have many security
> vulnerabilities.** vslop is written entirely by an AI coding agent and has
> never been reviewed by a human. A virtual machine is a security boundary,
> and this one is not to be trusted as one: software inside the guest may be
> able to crash vslop, or break out of the VM and run code on your machine
> with your rights. Its first security review found two such escapes
> ([SECURITY.md](SECURITY.md)). They are fixed, but there are certainly more.
> Do not run untrusted guests, malware or anything you would not run on the
> host itself, and do not use it where security matters. Use at your own risk.

A small PC virtual machine for Windows, built on the Windows Hypervisor
Platform. The program is called `vslop`.

## Why

To replace VirtualBox on Windows. VirtualBox brings its own hypervisor, which
runs poorly once the Windows hypervisor is active, and keeping that off is
increasingly impractical: WSL2, Docker Desktop and Windows security features
all turn it on. `vslop` is built on the Windows hypervisor instead, so there is
nothing to conflict with. It therefore needs the "Windows Hypervisor Platform"
feature and cannot run without it.

The same machine also builds for Linux on KVM, which is where most of it is
developed and tested.

## Status

Early, but Linux desktops run. What has actually been run, as of 2026-12-16:

| Guest                                          | Windows (WHP)      | Linux (KVM) |
|------------------------------------------------|--------------------|-------------|
| Test boot image (`tests/bootdemo.img`)         | works              | works       |
| FreeDOS from floppy, to a prompt               | works              | works       |
| Benchmark image (`bench/`)                     | works              | works       |
| Ubuntu 24.04 desktop live ISO through UEFI (OVMF): SATA, USB mouse and keyboard, network, 2 CPUs | works | works |
| Linux disk of an existing VirtualBox VM (`.vdi`) | works            | works       |
| Linux kernel started directly, serial console  | written, never run | works       |
| Linux from an ISO through the built-in BIOS, IDE disk and CD | written, never run | works, with a caveat below |
| Windows 11 installer through UEFI with `-tpm`: setup runs and passes its hardware check | works (installation not finished yet) | not tried |

The Windows results are manual sessions run by the project owner.
Caveat: on the development machine, itself a VirtualBox guest, Linux guests
that load kernel modules crash intermittently because of VirtualBox's nested
virtualization (QEMU crashes there the same way), so the full ISO boot is
verified in CI. Not for malware analysis yet: see Stage S in
[docs/ROADMAP.md](docs/ROADMAP.md), which has the plan.

## Quick start

### Windows

1. Enable the hypervisor feature, then reboot. In an Administrator PowerShell:

       Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All

2. Build, from an "x64 Native Tools Command Prompt" (Visual Studio with the
   Windows SDK) or with MinGW-w64 `gcc` on the PATH:

       build.bat

3. Run:

       build\vslop -fda build\bootdemo.img

   A window opens, prints "vslop test OK" and echoes what you type.
   F11 resets, F12 releases the mouse, clicking the window captures it.
   Ctrl+Shift+V types the Windows clipboard's text into the guest (US layout).

### Linux

Needs `gcc`, `make` and read/write access to `/dev/kvm`.

    make
    build/vslop -fda tests/bootdemo.img

The guest's text screen is drawn in the terminal. Ctrl-] quits.

`make` also cross-compiles `build/vslop.exe` when MinGW-w64 is installed, so
`build/` can be copied to a Windows machine as it is.

## Usage

    vslop [-m MB] [-fda floppy.img] [-hda disk.img] [-cdrom disc.iso] [-boot cda]
    vslop -kernel bzImage [-initrd FILE] [-append "CMDLINE"] [-m MB]
    vslop -bios OVMF.fd [-cdrom disc.iso] [-hda disk.img] [-kernel bzImage ...]
    vslop -create disk.img SIZE_MB

| Option     | Meaning |
|------------|---------|
| `-fda`, `-hda`, `-cdrom` | Floppy image, hard disk image (raw, or a VirtualBox `.vdi`), ISO image |
| `-boot`    | Boot order, letters `a` floppy, `c` hard disk, `d` CD (default `cda`) |
| `-m`       | Guest RAM in MB (default 512) |
| `-kernel`, `-initrd`, `-append` | Start a Linux kernel directly; see below |
| `-bios`    | Start a UEFI firmware image (OVMF) instead of the built-in BIOS; the window shows its screen, the console its serial port |
| `-ahci`, `-ide` | Controller for the hard disk and CD: AHCI (SATA; default with `-bios`) or IDE (default otherwise) |
| `-net user` | Intel 82574L network card with built-in NAT: the guest gets 10.0.2.15 by DHCP, reaches the internet through the host and the host itself at 10.0.2.2; no admin rights needed. Default `-net none` |
| `-usb`     | USB 3 controller with a tablet and keyboard: once the guest has a USB driver, the pointer follows the host's without capture |
| `-tpm FILE` | TPM 2.0 (for UEFI firmware and the OS; Windows 11 needs one). Its permanent state (keys, NV memory) is kept in FILE, created if missing. Only in builds made with libtpms (see "Licences of linked libraries") |
| `-smp`     | Number of virtual CPUs (needs the APIC; default 1) |
| `-noapic`  | No local or I/O APIC, no ACPI tables: the 8259 PIC only |
| `-create`  | Make a blank disk image and exit |
| `-nofast`  | Answer every BIOS call in the host (slower; for comparison) |
| `-accel`   | Hypervisor: `whp` on Windows, `kvm` on Linux. Each build has only its own, and uses it by default |

The Linux build adds options for scripted runs (`-keys`, `-expect`,
`-timeout`, `-trace`, `-screenshot FILE.png`); `build/vslop` with no arguments lists them.

### Booting Linux

    vslop -kernel bzImage -initrd initrd.gz

The kernel is started directly, with no BIOS and no window: the terminal
`vslop` was started from is the guest's serial console, and Ctrl-] quits.
With `-bios OVMF.fd` as well, the UEFI firmware starts the kernel instead.

### VirtualBox disks

`-hda MyVM.vdi` uses a VirtualBox disk as it is, reading and writing it in
place (shut the VM down in VirtualBox first). Snapshots (differencing images)
are not supported yet. A Windows guest installed on VirtualBox's SATA
controller needs vslop's AHCI controller, which is not written yet; Linux
guests switch to IDE by themselves.

`tests/test_linux_boot.sh` does this end to end: it downloads Alpine Linux's
kernel, builds a BusyBox initrd with `tests/make_initrd.py`, and boots it to a
shell.

Known gaps: the guest's clock is off by the host's UTC offset, and this mode
has not been run on Windows yet.

## How it performs

`bench/` builds a bootable benchmark floppy. On the owner's machine, with the
Windows hypervisor on, `vslop` ran guest code at full speed from the first
instruction, where VirtualBox interpreted it about 200 times slower until the
guest enabled the A20 line. Numbers, method and caveats are in
[bench/README.md](bench/README.md).

## Repository layout

| Path     | Contents |
|----------|----------|
| `src/`   | The program: `vslop_core.h` (the machine: devices, BIOS, boot logic), `vslop.c` (Windows), `vslop_kvm.c` (Linux), `bios_fast.S` |
| `tests/` | Test scripts, the device model tests and the test boot image |
| `tools/` | Scripts that generate or run test material |
| `bench/` | The benchmark image and its results |
| `docs/`  | Design documents and the project website |
| `build/` | All build output (not in git) |

## Testing

    make test

runs everything that can run on the machine at hand: device model tests, the
BIOS fast-path check (under QEMU), the boot image, and a real Linux boot. The
last two need `/dev/kvm`; tests skip themselves when something they need is
missing. CI builds on Linux and with MSVC on Windows, but hosted runners have
no hypervisor, so a green build means it compiles, not that it runs.

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) - how it works
- [docs/ROADMAP.md](docs/ROADMAP.md) - staged plan and acceptance tests
- [docs/QUESTIONS.md](docs/QUESTIONS.md) - open questions and known oddities
- [bench/README.md](bench/README.md) - benchmark method and results
- [AGENTS.md](AGENTS.md) - working rules and current state, for whoever (or
  whichever agent) continues the work
- [Project website](https://c0nfund0.github.io/VirtualSlop/) (source in `docs/`)

## License

GNU General Public License, version 2 or (at your option) any later version,
which keeps it compatible with QEMU (licensed under GPL version 2), so code
can move between the two projects.
See [LICENSE](LICENSE). In short: you may use, change and redistribute
VirtualSlop, but if you distribute a modified version or a program built from
it, you must make its source available under the same license.

### Licences of linked libraries

The TPM (`-tpm`) is libtpms (https://github.com/stefanberger/libtpms; its
TPM 2.0 code is the TCG reference implementation under the TCG/IBM BSD-style
licence, whose notices must be kept), which uses OpenSSL 3 (Apache License
2.0). The Apache licence is compatible with GPL version 3 but not with
version 2, so a vslop program built with the TPM (linked with libtpms and
OpenSSL) is distributed under the GPL version 3. vslop's own source stays
GPL-2.0-or-later, and a build without libtpms has no such dependency.
`make` links libtpms when it finds it in `build/third_party/libtpms`
(`tools/fetch_libtpms.sh` puts Ubuntu's package there); for the Windows build,
`tools/build_mingw_tpm.sh` cross-compiles OpenSSL and libtpms into
`build/third_party/mingw`.
