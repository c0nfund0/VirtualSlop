/*
 * ===========================================================================
 *  VirtualSlop / vslop - FEATURE LIST AND ROADMAP for the website
 *  index.html renders both from this file (assets/site.js); nothing else
 *  reads it. Edit it when a release adds a feature or the roadmap changes.
 * ===========================================================================
 *
 *  How to update
 *  -------------
 *  1. Change `lastUpdated` (YYYY-MM-DD) and, at a release, `release`.
 *  2. Features: add a row to the right group. `since` is the version that
 *     brought it; `win` / `linux` are "yes" or "no" (does the Windows/WHP or
 *     the Linux/KVM build have it). Plain strings; `backticks` render as code.
 *  3. Roadmap: one entry per milestone, from docs/ROADMAP_1.0.md, short.
 *  4. Reload the page. There is no build step.
 *
 *  Keep it plain: what vslop does, not who ran what when. Test history
 *  belongs in CHANGELOG.md, docs/STATE.md and docs/BENCH_REPORTS.md.
 */
window.VSLOP_STATUS = {

  lastUpdated: "2026-12-29",
  release: "0.6.5",

  /* ---- badge vocabulary for the Windows / Linux columns ---- */
  statuses: {
    "yes": { label: "Yes", tone: "ok",   meaning: "This build has it." },
    "no":  { label: "No",  tone: "mute", meaning: "Not in this build." }
  },

  /* ---- the feature list ---- */
  features: [
    { group: "CPU and platform", items: [
      { name: "Windows host (WHP) and Linux host (KVM)", detail: "the same machine on the Windows Hypervisor Platform and on Linux's KVM; no kernel driver of its own", since: "0.1", win: "yes", linux: "yes" },
      { name: "Windows 11 guests", detail: "setup's hardware check passes with no workarounds: UEFI, Secure Boot, TPM 2.0, several CPUs", since: "0.1", win: "yes", linux: "yes" },
      { name: "Linux and older guests", detail: "Linux from an ISO through UEFI, a kernel started directly (`-kernel`), DOS and old boot loaders on the built-in BIOS", since: "0.1", win: "yes", linux: "yes" },
      { name: "UEFI, ACPI, SMBIOS", detail: "OVMF firmware (bundled with the release since 0.4.1), each VM with its own variable store", since: "0.1", win: "yes", linux: "yes" },
      { name: "Secure Boot", detail: "Microsoft's keys, UEFI variables kept in a file (`-bios-vars`)", since: "0.1", win: "yes", linux: "yes" },
      { name: "TPM 2.0", detail: "libtpms with the physical presence interface (`-tpm`)", since: "0.1", win: "yes", linux: "yes" },
      { name: "TPM state encrypted for the user", detail: "`-tpm-protect user`: the TPM's state file encrypted with DPAPI for the Windows user and tied to the VM, so a copied VM folder does not give away BitLocker's or Windows Hello's keys; off by default", since: "0.6.5", win: "yes", linux: "no" },
      { name: "Several CPUs", detail: "`-smp N`, local and I/O APIC", since: "0.1", win: "yes", linux: "yes" },
      { name: "Guest CPU priority and CPU limit", detail: "the guest CPUs' threads at time-critical priority when the host has cores to spare, so the host's programs do not stall the guest (`-priority`); `-cpu-limit` caps a background VM", since: "0.6.4", win: "yes", linux: "no" },
      { name: "Nested virtualization", detail: "`-nested`: KVM (or vslop) inside a Linux guest, on Intel VT-x and AMD-V", since: "0.1", win: "yes", linux: "yes" },
      { name: "Hyper-V enlightenments", detail: "`-hyperv`: paravirtual clock, timers and interrupts for Windows guests; experimental, off by default", since: "0.4", win: "yes", linux: "yes" },
      { name: "Entropy for the guest", detail: "virtio-rng, on by default (`-rng`)", since: "0.4", win: "yes", linux: "yes" },
      { name: "Large pages for guest RAM", detail: "`-mem-pages`; experimental, off by default", since: "0.2", win: "yes", linux: "yes" }
    ]},
    { group: "Storage", items: [
      { name: "Disk controllers", detail: "IDE, AHCI (SATA), virtio-blk; up to 8 more disks and CDs (`-drive`)", since: "0.1", win: "yes", linux: "yes" },
      { name: "NVMe for the boot disk", detail: "`-hd-bus nvme`; Windows 10/11 and Linux use their built-in drivers, OVMF boots from it", since: "0.6", win: "yes", linux: "yes" },
      { name: "Disk images", detail: "raw images and VirtualBox `.vdi`/`.vbox` with their snapshot chains, used in place; TRIM", since: "0.1", win: "yes", linux: "yes" },
      { name: "Add and detach disks while the VM runs", detail: "VM window, manager or control port; kept in vm.cfg", since: "0.6", win: "yes", linux: "yes" },
      { name: "Change the CD while the VM runs", detail: "Devices > Insert Guest Tools CD, `cdrom insert` / `cdrom eject`", since: "0.5", win: "yes", linux: "yes" },
      { name: "Clone and resize", detail: "`vslop clone` (full or linked to a snapshot), `vslop -resize`", since: "0.4", win: "yes", linux: "yes" },
      { name: "Safe on a full or removed host drive", detail: "the VM pauses and resumes once there is space again or the drive is back", since: "0.5", win: "yes", linux: "yes" }
    ]},
    { group: "Network", items: [
      { name: "Built-in NAT", detail: "virtio-net or Intel e1000e, up to 4 cards (`-nic`), IPv4 and IPv6, no admin rights; the guest reaches the host only if allowed", since: "0.1", win: "yes", linux: "yes" },
      { name: "Restricted networks", detail: "internet only, this computer only, or isolated; internal networks between VMs (`-net internal=NAME`)", since: "0.4", win: "yes", linux: "yes" },
      { name: "DNS control and packet capture", detail: "a DNS log, own names from a hosts file, a sinkhole, redirects to a local port; pcap capture for Wireshark", since: "0.4", win: "yes", linux: "yes" },
      { name: "Bridged networking", detail: "`-net bridge,ifname=NAME`: the guest on the LAN with its own MAC and DHCP address; a TAP-Windows adapter on Windows, a tap device on Linux", since: "0.6", win: "yes", linux: "yes" },
      { name: "Bandwidth limits per card", detail: "`rate=`, `rate-in=`, `rate-out=` on each card", since: "0.6", win: "yes", linux: "yes" }
    ]},
    { group: "Display, sound and 3D", items: [
      { name: "Display", detail: "standard VGA and virtio-gpu, resizable window, full screen", since: "0.1", win: "yes", linux: "yes" },
      { name: "3D for Linux guests", detail: "`-gpu3d on`: the guest's OpenGL runs on the host GPU through virglrenderer (Linux: a build with virglrenderer)", since: "0.4.3", win: "yes", linux: "yes" },
      { name: "VM window", detail: "a menu bar on demand, a host key of your choice (Right Ctrl, the Windows key, AltGr+Right Shift...), pause shown on the screen", since: "0.2", win: "yes", linux: "yes" },
      { name: "Sound", detail: "Intel HD Audio (`-audio`)", since: "0.2", win: "yes", linux: "yes" },
      { name: "Screenshots and recording", detail: "screen and sound: MP4 (H.264 + AAC) on Windows, AVI (MJPEG + PCM) on both", since: "0.2", win: "yes", linux: "yes" },
      { name: "VNC", detail: "`-vnc`: screen, keyboard and mouse from any VNC viewer; 127.0.0.1 unless a password is set", since: "0.2", win: "yes", linux: "yes" }
    ]},
    { group: "USB", items: [
      { name: "USB 3 tablet and keyboard", detail: "the mouse without capture; virtio-input as an alternative", since: "0.1", win: "yes", linux: "yes" },
      { name: "Host USB devices", detail: "sticks, serial adapters, webcams over USB/IP (usbipd-win on Windows, usbip on Linux); attach and detach while running", since: "0.2", win: "yes", linux: "yes" }
    ]},
    { group: "Snapshots", items: [
      { name: "Live snapshots", detail: "the running machine and its disks together, also with shared folders in use", since: "0.3", win: "yes", linux: "yes" },
      { name: "Snapshots with Hyper-V or nested virtualization", detail: "live snapshots with `-hyperv` on and while the guest runs its own hypervisor (KVM, WSL2, Hyper-V); the guest's clock and the TPM's state go back with the machine", since: "0.6.5", win: "yes", linux: "yes" },
      { name: "3D snapshots", detail: "live snapshots while the guest uses `-gpu3d`: its GL state and 3D textures are saved and made again on load", since: "0.6", win: "yes", linux: "yes" },
      { name: "Disk snapshots", detail: "take, restore and delete (`vslop -snapshot`, `vslop snapshot`, the manager's Snapshots window); take and restore also while the VM runs, delete with it powered off", since: "0.2", win: "yes", linux: "yes" },
      { name: "Save state", detail: "`vslop stop NAME --save`: the next start continues where it stopped", since: "0.4", win: "yes", linux: "yes" }
    ]},
    { group: "Guest tools", items: [
      { name: "Shared folders", detail: "virtio-fs with Linux's own driver and with Windows' (viofs + WinFsp)", since: "0.1", win: "yes", linux: "yes" },
      { name: "Guest tools disc", detail: "bundled with the release: the drivers for Windows guests and an install script (`-guest-tools`)", since: "0.4.1", win: "yes", linux: "yes" },
      { name: "Guest agent", detail: "clipboard both ways, files to and from the guest, the guest's IP addresses, a clean shutdown, the clock set after a pause or host sleep", since: "0.1", win: "yes", linux: "yes" }
    ]},
    { group: "VM manager", items: [
      { name: "VM manager window", detail: "`vslop-manager.exe`: create, configure, start, pause and stop VMs; import VirtualBox VMs and command lines; update check", since: "0.1", win: "yes", linux: "no" },
      { name: "Groups and tags", detail: "a group and tags per VM, the list ordered and filtered by them", since: "0.6", win: "yes", linux: "no" },
      { name: "Show command line", detail: "the exact `vslop.exe` command the manager starts a VM with, ready to copy; secrets hidden", since: "0.6", win: "yes", linux: "no" },
      { name: "Portable VM folders", detail: "paths inside a VM's folder are kept relative and the firmware as `bundled:`, so a moved VM folder still starts; the manager repairs one moved before", since: "0.6.4", win: "yes", linux: "yes" },
      { name: "Background VMs", detail: "VMs without a window (`-display none`); on Windows also as services", since: "0.1", win: "yes", linux: "yes" },
      { name: "VM commands", detail: "`vslop list`, `start`, `stop`, `show`, `set`, `clone`, `usb` on the manager's VMs from a command line", since: "0.2", win: "yes", linux: "yes" }
    ]},
    { group: "Security and sandbox", items: [
      { name: "Process sandbox", detail: "always on: vslop restricts its own process once the guest runs", since: "0.2", win: "yes", linux: "yes" },
      { name: "Secure device profile", detail: "`-profile secure`: paravirtual devices only, for guests you trust less", since: "0.2", win: "yes", linux: "yes" },
      { name: "Fuzzed and reviewed", detail: "every guest-facing device fuzzed in CI; findings and their fixes in SECURITY.md", since: "0.1", win: "yes", linux: "yes" }
    ]},
    { group: "Control API and debugging", items: [
      { name: "Control port", detail: "keys, mouse, screenshots, snapshots, disks, registers and memory over a local port with a token; a stable API since 0.4 (docs/CONTROL_API.md)", since: "0.1", win: "yes", linux: "yes" },
      { name: "GDB stub", detail: "registers, memory, breakpoints, watchpoints and single-step on every CPU", since: "0.1", win: "yes", linux: "yes" },
      { name: "Serial port over TCP and debug traces", detail: "`-serial tcp:PORT`; `VSLOP_DEBUG` traces, switchable while the guest runs", since: "0.1", win: "yes", linux: "yes" }
    ]}
  ],

  /* ---- known issues: short, with the workaround ---- */
  issues: [
    { title: "Not a boundary for hostile guests yet", note: "vslop has had AI-run security reviews and is fuzzed, but no independent human audit. Do not use it to contain malware." },
    { title: "Programs not code-signed", note: "Windows SmartScreen may warn on the first start (\"More info\", \"Run anyway\"). Signing is planned for 1.0.0." }
  ],

  /* ---- the roadmap, from docs/ROADMAP_1.0.md ---- */
  roadmap: [
    { version: "0.7.0", title: "Appliances, desktop integration, 3D for Windows guests", items: [
      "Import and export OVA/OVF appliances; the export dialog also shows the commands that convert the disks by hand for QEMU, VirtualBox and VMware",
      "Combine a disk's snapshots into one image in the manager, with a progress bar (MB and %) for that and for deleting a snapshot",
      "3D for Windows guests",
      "On Windows, a Windows guest run by Hyper-V (`engine = hcs`) with a partition of the host's GPU (`gpu = partition`), shown in vslop's window",
      "Several monitors, a microphone (off by default), drag and drop of files, a seamless mode; RDP if it turns out simple",
      "An empty CD drive in every VM with Devices > Insert disc..., AltGr characters in guests, no stutter during heavy disk writes",
      "Disk tests in the vslbench64 benchmark: random and sequential reads and writes on AHCI, NVMe and virtio-blk",
      "If time allows: a finer boot trace, faster receive of many small packets, a halted CPU woken sooner on AMD"
    ]},
    { version: "1.0.0", title: "Signing, installation and stability", items: [
      "Signed Windows programs and an installer; every feature run on Windows, on AMD and Intel hosts",
      "A list of guests (Windows 11 and 10, Ubuntu, Fedora, Debian, Alpine, FreeDOS) run automatically for every release candidate",
      "A finished user guide with troubleshooting, and published performance figures against VirtualBox and Hyper-V",
      "Release candidates on the update channel, soak tests of several days, nothing new between the first candidate and 1.0",
      "From 1.0 on, VM files, options and scripts keep working: an incompatible change needs 2.0"
    ]},
    { version: "1.1.0", title: "Isolated analysis sessions", items: [
      "A manager preset for a disposable session: network off or one isolated card, no shared folders, USB or clipboard, a private copy of the disk"
    ]},
    { version: "Linux release", title: "On hold", items: [
      "A Linux VM manager like the Windows one, and `.deb`/`.rpm` packages"
    ]},
    { version: "After 1.0", title: "Wanted later", items: [
      "Port forwarding, RDP or SPICE, PXE boot, disk encryption, network filters, PCI and GPU passthrough, a chosen CPU layout (sockets, cores, hyper-threads)"
    ]},
    { version: "Not in 1.0", title: "Said openly", items: [
      "macOS hosts, live migration between hosts, disk formats other than raw and VirtualBox `.vdi` (qcow2, vhdx)"
    ]}
  ]
};
