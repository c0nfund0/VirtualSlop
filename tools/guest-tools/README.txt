vslop guest tools
=================

Drivers and scripts for guests running in vslop. Attach this disc with
    vslop ... -guest-tools [vslop-tools.iso]
(a second CD drive; your -cdrom stays where it is).

Windows 10/11 (x64): open the disc, right-click install.cmd, Run as
administrator. It installs, after checking each signature:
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
  - viomem: the virtio memory device (vslop -mem-max), for changing the
    VM's memory while Windows runs
  - viostor: the virtio-blk disk driver (vslop -hd-bus virtio), made a boot
    driver so the system disk can move to virtio-blk: run install.cmd
    while Windows still starts from SATA, shut down, start vslop with
    -hd-bus virtio. If Windows then stops with INACCESSIBLE_BOOT_DEVICE,
    start it with -hd-bus ahci again (nothing is lost) and report it.
    New installs: in Windows Setup's "Where do you want to install
    Windows?", Load driver > Browse > this disc's
    windows\drivers\viostor\w11\amd64 (w10 for Windows 10).
  - the fast view for vslop's HCS engine (vslop -engine hcs: the VM run by
    Hyper-V, with -gpu partition the host's GPU): the Virtual Display
    Driver (a virtual monitor rendered on the GPU partition, signed by
    SignPath Foundation; install checks that signature and trusts that one
    publisher) and the VSlopScreen service (vslop-screen.exe), which
    streams the guest's screen to vslop's window and applies what vslop
    staged for it (its own updates, the host's display driver files).
    Installed by default only in an HCS VM; -Screen installs it under
    vslop's own engine too (the service then stays idle). Before switching
    a VM to -engine hcs, run install.cmd -HcsPrep once under vslop's own
    engine: it checks BitLocker is off, makes Windows boot from Hyper-V's
    SCSI, turns hibernation off (windows\hcs-prep.ps1) and installs the
    fast view. install.cmd -UninstallScreen removes it.
Options (install.ps1): -NoFs, -NoGpu, -NoNet, -NoAgent, -NoInput, -NoDisk, -NoClock, -NoScreen, -Screen, -HcsPrep,
-NoService (the agent without its vslop-agent-svc service). Running it again updates in place.
install.cmd -UninstallAgent removes the guest agent (program, logon entry)
and takes back the clock right from the accounts install granted it to;
drivers and the shared-folder service stay.
windows\serial-console.ps1 (optional) turns on Windows' serial console for
-serial tcp: (test automation).

Linux: in a terminal, as your desktop user, sh /path/to/disc/install.sh (not
as root; see linux/README.txt). The kernel already has the drivers.

Contents (pinned versions; tools/guest-tools.lock in vslop's sources):
@CONTENTS@

Licences
  virtio-win drivers: BSD-3-Clause, windows/drivers/LICENSE-virtio-win.txt;
    sources at https://github.com/virtio-win/kvm-guest-drivers-windows
  WinFsp: GPLv3 with a FLOSS exception (https://github.com/winfsp/winfsp,
    sources at the release's tag); the installer is WinFsp's own, unchanged
    (if you pass this disc on, GPLv3 asks that its source reaches the
    recipients too: https://github.com/winfsp/winfsp/archive/refs/tags/v2.2.tar.gz)
  Virtual Display Driver (windows\vdd): MIT, windows\vdd\
    LICENSE-VirtualDisplayDriver.txt; sources at
    https://github.com/VirtualDrivers/Virtual-Display-Driver (its driver
    derives from Microsoft's IddSampleDriver, MS-PL, see
    windows\vdd\NOTICE-Microsoft-samples.txt; only the signed
    binaries are on this disc, unchanged)
  App Sandbox Virtual Audio (windows\vad): MIT, windows\vad\
    LICENSE-AppSandbox.txt; sources at
    https://github.com/jamesstringer90/appsandbox, tools/vad (it
    derives from Microsoft's audio driver sample, MS-PL, see
    windows\vad\NOTICE-Microsoft-samples.txt; only the signed driver is
    on this disc, unchanged)
  The scripts, vslop-agent, vslop-screen and vslop-vdd on this disc:
    GPL-3.0-or-later, part of vslop (sources: tools/guest-agent in vslop's
    repository). linux/gpup's dxgkrnl build files: GPL-2.0-or-later (see
    linux/README.txt).
This disc is an aggregate of separate programs; none of them is linked
into vslop.
