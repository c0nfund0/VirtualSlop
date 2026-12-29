vslop guest tools
=================

Drivers and scripts for guests running in vslop. Attach this disc with
    vslop ... -guest-tools [vslop-tools.iso]
(a second CD drive; your -cdrom stays where it is).

Windows 10/11 (x64): open the disc, right-click install.cmd in the windows
folder, Run as administrator. It installs, after checking each signature:
  - viofs: the shared-folder driver, plus WinFsp and the VirtioFsSvc
    service, so -share folders appear as drive letters
  - viogpudo: the virtio-gpu display driver
  - NetKVM: the virtio-net network driver (vslop -net user,model=virtio)
  - vioserial and vslop-agent.exe: clipboard both ways and files with the
    host (vslop -agent, on by default except with -profile secure); the agent starts
    at logon and right after installing, and install says whether it
    reached vslop (or that the VM has no agent port: start vslop with
    -agent); files from the host land in Downloads\vslop, and
    right-click > Send to > VirtualSlop host sends a file to the host;
    it also tells vslop the guest's addresses, shuts Windows down when
    vslop asks (Shut down tries it before the power button) and sets the
    clock after a snapshot load. For the clock, install grants the user
    at the desktop (that one account) the right to set it
    (SeSystemtimePrivilege, from the next logon; an administrator's
    everyday token under UAC does not carry it, a standard user's does)
    and says so; -NoClock skips that. vslop-agent.exe --no-power /
    --no-time turn shutdown and the clock off
  - vioinput: the virtio keyboard and tablet (vslop -virtio-input and
    -profile secure)
  - viorng: the virtio entropy device (vslop -rng, on by default)
  - viostor: the virtio-blk disk driver (vslop -hd-bus virtio), made a boot
    driver so the system disk can move to virtio-blk: run install.cmd
    while Windows still starts from SATA, shut down, start vslop with
    -hd-bus virtio. If Windows then stops with INACCESSIBLE_BOOT_DEVICE,
    start it with -hd-bus ahci again (nothing is lost) and report it.
    New installs: in Windows Setup's "Where do you want to install
    Windows?", Load driver > Browse > this disc's
    windows\drivers\viostor\w11\amd64 (w10 for Windows 10).
Options (install.ps1): -NoFs, -NoGpu, -NoNet, -NoAgent, -NoInput, -NoDisk, -NoClock,
-NoService (the agent without its vslop-agent-svc service). Running it again updates in place.
install.cmd -UninstallAgent removes the guest agent (program, logon entry)
and takes back the clock right from the accounts install granted it to;
drivers and the shared-folder service stay.
windows\serial-console.ps1 (optional) turns on Windows' serial console for
-serial tcp: (test automation).

Linux: see linux/README.txt (the kernel already has the drivers).

Contents (pinned versions; tools/guest-tools.lock in vslop's sources):
@CONTENTS@

Licences
  virtio-win drivers: BSD-3-Clause, windows/drivers/LICENSE-virtio-win.txt;
    sources at https://github.com/virtio-win/kvm-guest-drivers-windows
  WinFsp: GPLv3 with a FLOSS exception (https://github.com/winfsp/winfsp,
    sources at the release's tag); the installer is WinFsp's own, unchanged
    (if you pass this disc on, GPLv3 asks that its source reaches the
    recipients too: https://github.com/winfsp/winfsp/archive/refs/tags/v2.2.tar.gz)
  The scripts and vslop-agent on this disc: GPL-3.0-or-later, part of vslop
    (sources: tools/guest-agent in vslop's repository).
This disc is an aggregate of separate programs; none of them is linked
into vslop.
