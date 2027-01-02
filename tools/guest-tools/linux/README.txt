vslop guest tools - Linux guests

Linux needs nothing from this disc: the drivers for vslop's devices are part
of the kernel (virtiofs for shared folders, virtio_gpu for the virtio-gpu
display, e1000e, ahci, xhci_hcd/usbhid, tpm_crb).

Shared folders (vslop -share TAG=DIR):
    sudo mkdir -p /mnt/TAG
    sudo mount -t virtiofs TAG /mnt/TAG
  or for every boot, in /etc/fstab:
    TAG  /mnt/TAG  virtiofs  defaults,nofail  0 0

Clipboard and files with the host (vslop -agent, on by default except with -profile secure): the kernel's virtio_console driver plus vslop-agent, a
static program on this disc (its source is in linux/src). Set it up from
a terminal in your desktop session, as yourself (not root):
    sh /path/to/disc/install.sh
It asks sudo once to install the clipboard tool your session needs
(wl-clipboard on Wayland, xclip on X11) and a udev rule that gives the user
at the desktop the agent's port (/etc/udev/rules.d/70-vslop-agent.rules;
it also switches on CPUs added while the guest runs),
copies the agent to ~/.local/bin, adds an autostart entry, starts it and
says whether it is connected. Where systemd runs it also installs the
clock service (vslop-clock.service: the guest's clock set again after the
VM was paused, the host slept or a snapshot was loaded). Safe to run
again. Options: --no-packages, --no-root (prints the root commands
instead), --no-start, --no-clock, --no-send, --gpup (below).
Files from the host land in ~/Downloads/vslop. Send files to the host by
right-click on them (install.sh adds the entry for the file managers it
finds; run it again after installing another):
    GNOME Files, Caja:  Scripts > Send to VirtualSlop host (for you only)
    Thunar:             Send To > VirtualSlop host
    Nemo, Dolphin:      Send to VirtualSlop host
or with
    vslop-agent send FILE...
A notification says whether they arrived (notify-send: libnotify-bin on
Debian and Ubuntu). Both ways need file transfer on for the VM, which is
off by default: in vslop-manager Settings, Shared folders, Drag and drop,
or vslop -agent-files both. Folders: zip them first. To take the entries
away: sh install.sh --remove-send
Boot splash (Ubuntu): install.sh also puts the VirtualSlop logo in the
boot splash, in place of the firmware's; it shows from the next boot (a
Plymouth theme "vslop", vslop-logo.sh, and a rebuilt initramfs). A splash
theme you chose yourself is left alone, as are other distributions;
Kubuntu, Xubuntu and the like have their own theme: --logo replaces it.
--no-logo skips it; sh install.sh --remove-logo brings the previous splash
back (later runs then leave it, until --logo). Under the HCS engine the
picture Hyper-V's firmware draws before GRUB stays: vslop cannot change it.
Is it connected?   vslop-agent status
"no agent port": vslop was started with -agent off (or -noagent, or
-profile secure).
The agent also tells vslop the guest's addresses, shuts the guest down
when vslop asks (systemctl poweroff; Shut down tries it before the power
button) and has the host's time set (through the clock service, or itself
when run as root). --no-power and --no-time turn those off.

Clock: start vslop with -rtc utc for Linux guests (Linux keeps the hardware
clock in UTC).

Serial console (vslop -serial tcp:PORT): boot with console=ttyS0,115200 on
the kernel command line, or enable a getty: sudo systemctl enable --now
serial-getty@ttyS0.

The host's GPU under vslop's HCS engine (vslop -engine hcs -gpu partition,
the VM run by Hyper-V; Ubuntu 24.04 and later tried):
  Once, under vslop's own engine (it needs the network):
    sh /path/to/disc/install.sh --gpup
  (or sudo sh /path/to/disc/linux/gpup/vslop-gpup.sh setup). It installs
  dkms, a compiler, this kernel's headers, mesa-utils and vulkan-tools,
  downloads Microsoft's dxgkrnl driver (the WSL2 kernel's
  drivers/hv/dxgkrnl at a pinned commit, each file hash-checked; never on
  this disc), has DKMS build it for this and every later kernel, and
  enables vslop-gpup.service. Then shut down and start the VM with
  -engine hcs -gpu partition. At every boot there the service applies what
  vslop put in /var/lib/vslop/staged (the host's WSL and GPU libraries into
  /usr/lib/wsl, and with Secure Boot the module signing key vslop also
  enrolled in the VM: /var/lib/shim-signed/mok, the old pair kept as
  *.vslop-prev, dxgkrnl signed again) and loads dxgkrnl (/dev/dxg).
  Check it with: sudo sh gpup/vslop-gpup.sh status
  Programs choose the GPU themselves: the desktop keeps its own renderer,
  and a program run as
    GALLIUM_DRIVER=d3d12 MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA program
  draws with OpenGL on the host's GPU through Mesa's d3d12 driver (the
  adapter name picks the GPU when the host has more than one; use AMD or
  Intel for theirs). CUDA and nvidia-smi work without it (in
  /usr/lib/wsl/lib).

Licences: vslop-agent, install.sh and gpup/vslop-gpup.sh: GPL-3.0-or-later,
part of vslop. gpup/dxgkrnl (the DKMS build files: Makefile, dkms.conf,
dxg_compat.h): GPL-2.0-or-later, not vslop's GPL-3.0-or-later, because
they are built into the dxgkrnl module, whose source is Microsoft's,
GPL-2.0-only (a GPL-3.0 file cannot be part of a GPL-2.0-only program;
"or later" keeps them usable in vslop too). fetch-dxgkrnl.sh writes the
source and its licence notice (SOURCE.txt) into the DKMS source folder.
