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
    sh /path/to/disc/linux/install.sh
It asks sudo once to install the clipboard tool your session needs
(wl-clipboard on Wayland, xclip on X11) and a udev rule that gives the user
at the desktop the agent's port (/etc/udev/rules.d/70-vslop-agent.rules),
copies the agent to ~/.local/bin, adds an autostart entry, starts it and
says whether it is connected. Where systemd runs it also installs the
clock service (vslop-clock.service: the guest's clock set again after the
VM was paused, the host slept or a snapshot was loaded). Safe to run
again. Options: --no-packages, --no-root (prints the root commands
instead), --no-start, --no-clock.
Files from the host land in ~/Downloads/vslop; send one to the host with
    vslop-agent send FILE...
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
