vslop guest tools - Linux guests

Linux needs nothing from this disc: the drivers for vslop's devices are part
of the kernel (virtiofs for shared folders, virtio_gpu for the virtio-gpu
display, e1000e, ahci, xhci_hcd/usbhid, tpm_crb).

Shared folders (vslop -share TAG=DIR):
    sudo mkdir -p /mnt/TAG
    sudo mount -t virtiofs TAG /mnt/TAG
  or for every boot, in /etc/fstab:
    TAG  /mnt/TAG  virtiofs  defaults,nofail  0 0

Clipboard and files with the host (vslop -agent, on by default with
-guest-tools): the kernel's virtio_console driver plus vslop-agent, a
static program on this disc. Install it for your desktop session:
    sh /path/to/disc/linux/install.sh
(copies it to ~/.local/bin and adds an autostart entry; no root needed).
The clipboard needs xclip (X11, also XWayland) or wl-clipboard (Wayland).
Files from the host land in ~/Downloads/vslop; send one to the host with
    vslop-agent send FILE...
The agent needs read and write access to /dev/vport*p1 - see install.sh's
note if your distribution only lets root open it.

Clock: start vslop with -rtc utc for Linux guests (Linux keeps the hardware
clock in UTC).

Serial console (vslop -serial tcp:PORT): boot with console=ttyS0,115200 on
the kernel command line, or enable a getty: sudo systemctl enable --now
serial-getty@ttyS0.
