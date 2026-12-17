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
Options (install.ps1): -NoFs, -NoGpu, -NoNet. Running it again updates in place.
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
  The scripts on this disc: GPL-2.0-or-later, part of vslop.
This disc is an aggregate of separate programs; none of them is linked
into vslop.
