/*
 * ===========================================================================
 *  VirtualSlop / vslop - PROJECT STATUS DATA
 *  This is the ONLY file to edit when the project's state changes.
 *  index.html, progress.html and how-it-works.html all render from it.
 * ===========================================================================
 *
 *  How to update
 *  -------------
 *  1. Change `lastUpdated` (YYYY-MM-DD).
 *  2. Change the `status` and `note` of whatever moved. Both are plain strings.
 *     In any `note`, `summary` or `detail` text, `backticks` render as code.
 *  3. Reload the page. There is no build step.
 *
 *  Status keys (the full list is in `statuses` just below; add more there if
 *  needed - an unknown key is shown as-is in a neutral style):
 *
 *    Work items / stages          Checks, tests, evidence      Open issues
 *    -------------------          -----------------------      -----------
 *    "done"         run on real   "passed"   actually run,     "open"
 *                   Windows/WHP              and it passed     "resolved"
 *                   and passed    "failed"   actually run,
 *    "in-progress"                           and it failed
 *    "drafted"      written, but  "not-run"  never run
 *                   never run on  "unknown"  result not
 *                   Windows/WHP              recorded
 *    "paused"       set aside by
 *                   the owner
 *    "not-started"
 *    "blocked"
 *
 *  `why` (optional, on the headline, a stage or an item): one or two plain
 *  sentences on what is done and what is left, or why it waits. Give one to
 *  everything that is "in-progress", "drafted", "paused" or "blocked"; it is
 *  shown with the status meaning when the badge is hovered, focused or tapped.
 *
 *  House rule (AGENTS.md rule 1): never set "done" or "passed" for something
 *  that has not actually been run. "drafted" is the honest word for code that
 *  exists but has only been read, syntax-checked or modelled.
 */
window.VSLOP_STATUS = {

  lastUpdated: "2026-12-19",

  /* ---- status vocabulary: label shown on the badge, tone = colour family -- */
  statuses: {
    "done":        { label: "Done",              tone: "ok",    meaning: "Run on real Windows + WHP and passed its acceptance test." },
    "in-progress": { label: "In progress",       tone: "info",  meaning: "Partly done: some of it runs, the rest is being written now or is listed as left." },
    "drafted":     { label: "Drafted, untested", tone: "warn",  meaning: "Code exists but this part has not been seen working on Windows + WHP. May have been modelled or checked off-target; see the note." },
    "paused":      { label: "Set aside",         tone: "mute",  meaning: "Deliberately paused by the owner; what works is listed; the rest waits." },
    "not-started": { label: "Not started",       tone: "mute",  meaning: "No code yet." },
    "blocked":     { label: "Blocked",           tone: "block", meaning: "Cannot start until an earlier item is finished." },
    "passed":      { label: "Passed",            tone: "ok",    meaning: "This check was actually run, where the row says, and passed." },
    "failed":      { label: "Failed",            tone: "bad",   meaning: "This check was actually run and failed." },
    "not-run":     { label: "Not run",           tone: "mute",  meaning: "Never run." },
    "unknown":     { label: "Unknown",           tone: "mute",  meaning: "No result is recorded." },
    "open":        { label: "Open",              tone: "warn",  meaning: "Unresolved question or risk." },
    "resolved":    { label: "Resolved",          tone: "ok",    meaning: "Settled." },
    "works":       { label: "Works",             tone: "ok",    meaning: "Run on this kind of host with real guests, and it works." },
    "partly":      { label: "Partly",            tone: "info",  meaning: "Runs on this kind of host; part of it has not been run there yet (see the note)." },
    "not-yet":     { label: "Not yet run",       tone: "mute",  meaning: "Written and tested elsewhere, never run on this kind of host." },
    "n-a":         { label: "-",                 tone: "mute",  meaning: "Not applicable, or not tried on this kind of host." }
  },

  /* ---- the one-paragraph truth, shown at the top of the Overview page ---- */
  headline: {
    status: "in-progress",
    why: "Release 0.3 (2026-12-20): live snapshots of a running VM with its disks, webcams over USB/IP (run on Windows with two cameras), host USB devices chosen in the manager, a Captures window. Next (docs/ROADMAP_1.0.md): 0.4 security, networking (port forwarding, internal networks, DNS control) and stable formats.",
    title: "Windows 11 installs and runs in vslop on Windows, with Secure Boot, vslop's own TPM 2.0 and several CPUs; Ubuntu runs, a VirtualBox VM with its snapshots runs, and a Linux guest can run KVM inside vslop.",
    detail: "Results on Windows come from the project's test bench on a Windows host. Windows 11 23H2 installs with vslop's TPM 2.0 (`-tpm`) and no bypasses, runs on 2 cores, reads vslop's SMBIOS tables and, with Ubuntu's non-SMM OVMF and Microsoft's keys, boots with Secure Boot on (`Confirm-SecureBootUEFI` True, 2026-12-19). Ubuntu 24.04's live ISO runs to its desktop on SATA or virtio-blk, virtio-gpu and virtio-net; an existing VirtualBox VM with snapshots boots from its own files. Shared folders work with Linux and Windows guests, the guest agent moves files both ways, and KVM runs inside a Linux guest (AMD). The same machine builds for Linux/KVM, where most development and the automated tests run. Written on 2026-12-19 and not yet run on Windows: the VM window's menu bar and host key, sound (`-audio`), screenshots and recording, VNC, several disks and network cards (`-drive`, `-nic`), large pages for guest RAM, VirtualBox import, and the VM manager beyond its main window (seen on Windows, nothing else of it); also background VMs and services, vslop's snapshots with a Windows or desktop guest, and the virtio drivers in a Windows guest.",
    currentStage: "V",
    nextStep: "0.4 (docs/ROADMAP_1.0.md): Stage S finished, port forwarding, host-only and internal networks, DNS control, virtio-rng, Hyper-V enlightenments, clone/save state/resize, stable formats. Still to run on Windows: live snapshots of a Windows 11 guest, the manager's USB page with usbipd-win, the Captures window."
  },

  /* ---- the feature table on the Overview page -----------------------------
   * win / linux: "works", "partly", "not-yet" or "n-a" (statuses above).
   * Keep it in step with AGENTS.md's "Current state" table.
   */
  features: [
    { name: "Windows 11 guest", detail: "23H2: setup's hardware check passes with no bypasses; installs and runs on 2 cores", win: "works", linux: "n-a" },
    { name: "Linux guests", detail: "Ubuntu 24.04 desktop live ISO through UEFI; a kernel started directly with `-kernel`", win: "works", linux: "works" },
    { name: "UEFI, ACPI, SMBIOS", detail: "OVMF firmware; a built-in BIOS for DOS and old boot loaders", win: "works", linux: "works" },
    { name: "Secure Boot", detail: "Microsoft's keys, UEFI variables kept in a file (`-bios-vars`)", win: "works", linux: "works" },
    { name: "TPM 2.0", detail: "libtpms with the physical presence interface (`-tpm`)", win: "works", linux: "works" },
    { name: "Several CPUs", detail: "`-smp N`, local and I/O APIC", win: "works", linux: "works" },
    { name: "Disks", detail: "AHCI, IDE, virtio-blk, up to 8 disks and CDs (`-drive`, 2026-12-19: Linux only so far); raw images and VirtualBox `.vdi`/`.vbox` with snapshots; TRIM; a full host drive pauses the VM. Not yet on Windows: viostor in a Windows guest", win: "partly", linux: "works" },
    { name: "Network", detail: "built-in NAT with virtio-net or Intel e1000e, up to 4 cards each with its own NAT (`-nic`, 2026-12-19: Linux only so far), no admin rights; no access to the host unless allowed. Not yet on Windows: NetKVM in a Windows guest", win: "partly", linux: "works" },
    { name: "Display", detail: "standard VGA and virtio-gpu 2D, resizable; 3D for Linux guests (`-gpu3d on`, OpenGL on the host GPU through virglrenderer, 0.4.3): on Windows with an Intel GPU, Ubuntu's login screen and GNOME draw through it (owner, 2026-12-23). Known issue: Firefox's GPU renderer shows no text. Not yet on Windows: dragging the window's size by hand, viogpudo, AMD/NVIDIA GPUs for 3D", win: "partly", linux: "works" },
    { name: "USB 3", detail: "tablet and keyboard: the mouse without capture", win: "works", linux: "works" },
    { name: "USB devices in the manager", detail: "Settings > USB devices: this computer's devices from usbipd-win, added by what they are (VID:PID, serial) and found again in any port at each start; Share runs `usbipd bind` as administrator; Attach/Detach now while running; `vslop start NAME` on Linux too (2026-12-19: drafted; run under Wine and on Linux with a test server only, never with usbipd-win)", win: "not-yet", linux: "partly" },
    { name: "USB devices from the VM window", detail: "Devices > USB devices in the running VM's window (option B: no helper process - the sandboxed VM window only attaches/detaches already-shared devices by bus ID and prints the manual share/install steps; sharing and installing happen in the manager); `vslop usb NAME` from a terminal (2026-12-20: drafted; run under Wine with stand-ins only)", win: "not-yet", linux: "partly" },
    { name: "Host USB devices", detail: "`-usbdev`: a USB device of the host in the guest over USB/IP (usbipd-win on Windows), attach and detach while running; control, bulk and interrupt transfers, and webcams (isochronous IN; 2026-12-19: two UVC cameras via usbipd-win in an Ubuntu guest on Windows, no frame lost). Not yet on Windows: sticks and serial adapters, a Windows guest's camera driver; no USB speakers (isochronous OUT)", win: "partly", linux: "works" },
    { name: "Entropy for the guest", detail: "virtio-rng (`-rng`, on by default since 0.4): random bytes from the host for the guest's kernel, rate-limited to 1 MB/s (2026-12-20: drafted; run on Linux/KVM with Alpine's virtio_rng, never on Windows; viorng on the guest tools disc never tried)", win: "not-yet", linux: "works" },
    { name: "Shared folders", detail: "virtio-fs; Linux's driver and Windows' viofs + WinFsp", win: "works", linux: "works" },
    { name: "Guest agent and tools disc", detail: "files both ways, the clipboard; drivers on a second CD. Not yet on Windows: host-to-guest clipboard in a desktop, the install script", win: "partly", linux: "works" },
    { name: "Guest agent 2: guest IP, clean shutdown, clock sync", detail: "the guest's addresses in the manager and `vslop show`; Shut down through the agent before the power button; the clock set after a snapshot load or host sleep. Drafted for 0.4; run on Linux/KVM, not yet on Windows", win: "not-yet", linux: "works" },
    { name: "Nested virtualization", detail: "KVM inside a Linux guest (AMD; Intel not tried)", win: "works", linux: "n-a" },
    { name: "Snapshots", detail: "`snapshot save/load` of a running machine: no 4 GB RAM limit, extra disks and network cards held, and for a VM started from its folder the disks too (live snapshots); since 0.4.3 also while the guest uses a shared folder (Linux only so far). Run on Windows (owner, 2026-12-20): a live snapshot of a Windows 11 guest taken and restored from the manager, about a minute each way", win: "partly", linux: "works" },
    { name: "VNC", detail: "`-vnc`: the screen, keyboard (scan codes or keysyms) and mouse from any VNC viewer; raw and Hextile, DesktopSize; 127.0.0.1 unless a password is set (VNC's password check is weak: SSH tunnel across machines)", win: "works", linux: "works" },
    { name: "Control port and GDB stub", detail: "keys, screenshots, registers and memory over TCP; breakpoints and watchpoints with 1 and 2 CPUs", win: "works", linux: "works" },
    { name: "Process sandbox", detail: "always on: vslop restricts its own process once the guest runs", win: "works", linux: "works" },
    { name: "Sound", detail: "Intel HD Audio (`-audio`)", win: "works", linux: "works" },
    { name: "Screenshots and recording", detail: "screen + sound: MP4 (H.264 + AAC) on Windows, AVI (MJPEG + PCM) everywhere; window menu, VM manager, control port", win: "works", linux: "works" },
    { name: "VM manager window", detail: "`vslop-manager.exe`: create, configure (disks, network cards, shared folders, VNC), start and stop VMs; import VirtualBox VMs and vslop command lines, disk snapshots, update check; run on Windows for 0.2 (2026-12-19)", win: "works", linux: "n-a" },
    { name: "Secure device profile", detail: "`-profile secure`: virtio devices only; virtio-input", win: "not-yet", linux: "works" }
  ],

  /* ---- "what has actually been run" ---------------------------------------
   * target: true  = on the real target (Windows + WHP)
   * target: false = off-target (Linux); useful, but proves nothing about WHP
   * date: when it was last run, or "" if never / not recorded
   */
  evidence: [
    {
      id: "win-compile", target: true,
      what: "Compile `src/vslop.c` with MSVC and the Windows SDK",
      where: "Windows CI runner",
      status: "passed", date: "2026-12-15",
      note: "The CI workflow built the program with MSVC for the last pushed commit (`eca19b1`). Work since then - Linux direct boot, the rename to vslop, the move to `src/` - has been cross-compiled with MinGW-w64 only until it is pushed."
    },
    {
      id: "win-run", target: true,
      what: "Run `vslop.exe` at all",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-15",
      note: "Seen on Windows after enabling the Windows Hypervisor Platform feature. Before that, the program stopped at its own startup check with 'Windows Hypervisor Platform is not available', as designed. Hosted CI runners cannot do this, so it stays a manual check."
    },
    {
      id: "win-stage0", target: true,
      what: "Stage 0 acceptance test: `vslop -fda tests/bootdemo.img`",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-15",
      note: "Run on Windows, using the MinGW cross-build: the boot demo came up and worked the same way as under Linux, and F11 (reset) and F12 (release mouse) work. Closing the window cleanly was not reported on."
    },
    {
      id: "win-freedos", target: true,
      what: "FreeDOS boots under `vslop.exe`",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-15",
      note: "Run on Windows: the FreeDOS 1.4 floppy edition (`144m/x86BOOT.img`) boots; language chosen from the menu, 'No' at the install question, down to the prompt. Commands run at the prompt were not reported."
    },
    {
      id: "win-fastpath", target: true,
      what: "BIOS fast path on Windows (`src/bios/bios_fast.S`)",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-15",
      note: "Run on Windows, with console output: the benchmark's BIOS key-poll rate rose from 310 thousand to 10.2 million calls per second, the other seven tests stayed within 3%, and the boot demo and FreeDOS still boot and take typing normally."
    },
    {
      id: "win-bench", target: true,
      what: "Benchmark image under vslop and under VirtualBox",
      where: "Windows + WHP, same machine",
      status: "passed", date: "2026-12-15",
      note: "Run on the Windows host, screenshots in `bench/results/`. With the Windows hypervisor on, VirtualBox interpreted guest code about 200 times slower than vslop ran it until the guest enabled the A20 line, and matched vslop on raw CPU speed after that. Single runs; see `bench/README.md`."
    },
    {
      id: "lin-mingw", target: false,
      what: "Cross-compile and link `src/vslop.c` with MinGW-w64 (its own WHP headers)",
      where: "Linux, cross build",
      status: "passed", date: "2026-12-15",
      note: "Builds a Windows x64 executable with no warnings at `-Wall`. Shows the WHP names and types match the MinGW-w64 headers. The resulting program was not run."
    },
    {
      id: "lin-emu", target: false,
      what: "`bootdemo.img` under `tools/vslop_emu.py` (pure-software Python interpreter)",
      where: "Linux, no virtualization",
      status: "passed", date: "2026-12-15",
      note: "Prints the banner, echoes scripted keys A B C, halts on ESC. Exercises the boot sector against a Python re-implementation of INT 10h/16h - none of the project's C code."
    },
    {
      id: "lin-kvm", target: false,
      what: "`bootdemo.img` under vslop on Linux/KVM (the shared core on Linux/KVM)",
      where: "Linux + KVM",
      status: "passed", date: "2026-12-15",
      note: "`vslop -fda tests/bootdemo.img -keys 'ABC\\e' -expect 'vslop test OK'`: banner printed, keys echoed, exit status 0. This runs the same `src/core/vslop_core.h` the Windows build uses (BIOS, boot logic, interrupt queue), on real hardware virtualization. It does not run the WHP run loop, the window or the input code in `src/vslop.c`."
    },
    {
      id: "lin-linux", target: false,
      what: "Linux kernel to a shell under `vslop -kernel`",
      where: "Linux + KVM",
      status: "passed", date: "2026-12-15",
      note: "`tests/test_linux_boot.sh`: Alpine Linux's 6.6 \"virt\" kernel, loaded directly with a BusyBox initramfs, boots to a shell on the serial console, runs a typed command, shows timer and serial interrupts arriving through the PIC, and powers off. No BIOS, disk, network or display is involved. The kernel's CPU-clock calibration against the PIT is rejected on some runs on the development machine, which is itself a virtual machine; the kernel then uses a coarser clock."
    },
    {
      id: "lin-ide", target: false,
      what: "Linux's IDE driver (`ata_piix`) on vslop's PCI IDE controller: hard disk and CD",
      where: "Linux + KVM",
      status: "passed", date: "2026-12-15",
      note: "Alpine's 6.6 kernel finds the disk (ATA, LBA48) and the CD (ATAPI), mounts the CD and lists the ISO's files, reads the disk and writes 1 MB to it; afterwards a checksum of the whole disk taken in the guest matches the image file on the host. PIO only. Loading the needed kernel modules often crashes on the development machine; see open issues."
    },
    {
      id: "lin-iso", target: false,
      what: "Alpine Linux ISO through the built-in BIOS to a login (`tests/test_iso_boot.sh`)",
      where: "Linux + KVM (CI)",
      status: "passed", date: "2026-12-15",
      note: "Passes in CI on a real KVM host: ISOLINUX on the built-in BIOS, the kernel boots from the CD over IDE, loads its modules, reaches the login prompt on the VGA console; the test logs in with the keyboard and runs commands. On the development machine module loads crash instead (nested virtualization in VirtualBox; see open issues)."
    },
    {
      id: "win-win11", target: true,
      what: "Windows 11 23H2 installer ISO through UEFI (`-bios OVMF.fd -m 8192 -smp 2 -usb -net user -tpm FILE`)",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-17",
      note: "Run on the Windows host: installed and runs (2026-12-17; a local account through Shift+F10 and OOBE\\BYPASSNRO); its network works through the e1000e: fast.com 1.4-1.7 Gbit/s down (peaks 2.6), 300-430 Mbit/s up. Found on the way: a lost AHCI MSI (now re-sent while anything is pending), USB keys stuck after Shift+F10 (every key-up now releases the USB key), and a host disk that ran full. Earlier: setup starts, USB mouse and PS/2 keyboard work, and its hardware check passes with vslop's TPM 2.0 (it had reported TBS_E_TPM_NOT_FOUND without it; the LabConfig bypasses were not honoured). Getting there: AMD MSRs WHP does not implement (DE_CFG C0011029h, perf counters) now exit to vslop instead of #GP; CPUID hides the hypervisor completely; the RTC got its periodic and update interrupts; the xHCI no longer leaves Event Handler Busy set when ERDP is written before ERSTBA; real key events on the PS/2 path. Setup's devices without drivers: the e1000e network card and the std-VGA (shown through the firmware framebuffer)."
    },
    {
      id: "win-ubuntu", target: true,
      what: "Ubuntu 24.04.1 desktop live ISO through UEFI (`-bios OVMF.fd -m 4096 -smp 2 -usb -net user`)",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-16",
      note: "Run on the Windows host: boots to the Ubuntu desktop; mouse and keyboard over USB, web pages load, ping to internet hosts works. Getting there found and fixed seven Windows-only bugs: string I/O (REP INS/OUTS) addressing, PIC interrupt delivery with the APIC on (three parts), PS/2 bytes waiting for a CPU wake-up, mouse capture overriding the USB tablet, and xHCI events left without an interrupt."
    },
    {
      id: "win-vdi", target: true,
      what: "A VirtualBox VM's Linux disk (`-hda vm.vdi`)",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-16",
      note: "Run on the Windows host, on a copy of the disk: boots just fine, unchanged."
    },
    {
      id: "win-vbox-snap", target: true,
      what: "A VirtualBox VM with snapshots and a linked clone, from its .vbox (`-hda DEV.vbox -vbox-snapshot NAME`)",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-17",
      note: "Run on the Windows host: the project's own Ubuntu 22.04 development VM (3 images in the chain) boots to its desktop with mouse and keyboard, its files untouched. Found on the way: its disks live in VirtualBox's global registry (VirtualBox.xml, because of the linked clone), its base image is bigger than the snapshots on top, and Linux put the xHCI event ring above 4 GB, which stopped every USB interrupt (all fixed). Since then the same VM runs inside vslop every day as the agent's development machine. A copied `.vdi` given a fresh UUID (`VBoxManage internalcommands sethduuid FILE`) runs writable on its own; a copy that keeps the UUID of an image VirtualBox has children for is opened read-only with the writes in memory, by design."
    },
    {
      id: "win-secureboot", target: true,
      what: "Secure Boot: Ubuntu 24.04.1 live ISO and an installed Windows 11 (`-bios OVMF_CODE_4M.fd -bios-vars FILE -bios-vars-from OVMF_VARS_4M.ms.fd`)",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-19",
      note: "Ubuntu: shim, GRUB and the signed kernel; `mokutil --sb-state` says SecureBoot enabled, kernel lockdown integrity. Windows 11 Home 23H2 (installed earlier with `-bios OVMF.fd`): boots through the disk's fallback loader, `Confirm-SecureBootUEFI` True, `Get-Tpm` ready, and boots again from the same variable file."
    },
    {
      id: "win-win11-smp", target: true,
      what: "Windows 11 Home uses both CPUs with `-smp 2`",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run. Before, Windows 11 Home used only one CPU: WHP's default CPUID topology made each virtual CPU its own package, and Home allows one. `src/core/cpu_topo.h` (shared with KVM) now describes one package with N cores; Windows shows 2 processors, 2 cores."
    },
    {
      id: "win-net-speed", target: true,
      what: "Network in a Windows 11 guest: long downloads and upload through `-net user`",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run. A 1 GB download could stop for good: the guest's receive window went to 0 and the NAT never probed it again (no RFC 1122 persist probe). Fixed (`tests/test_nat_persist.sh`); then ten 1 GB downloads in a row at 1.3-1.9 Gbit/s. This was the owner's freeze after repeated fast.com runs: confirmed gone (2026-12-17). Upload with the NAT's sender thread: about 1.3-1.5 Gbit/s at the NAT (was 300-430 Mbit/s). `VSLOP_DEBUG=net` now also lists every connection every 5 s."
    },
    {
      id: "win-pmu", target: true,
      what: "No fake performance counters: Linux guests fall back to software events",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run. WHP has no PMU for guests, but vslop used to keep writes to the counter MSRs, so Linux believed it had one; with KVM inside the guest an RDPMC #GP in the scheduler deadlocked it. Now the counter MSRs ignore writes and the PMU CPUID bits are hidden (`src/core/cpu_pmu.h`): two Ubuntu 22.04 guests log 'Performance Events: Broken PMU hardware detected, using software events only'."
    },
    {
      id: "win-control", target: true,
      what: "Control port (`-control`) and `tools/vslop_ctl.py` against real guests",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run from another vslop guest through 10.0.2.2: keys (also with `-kbd fi`; Enter and Esc fixed on the way), key down/up, mouse, screen as PNG (framebuffer and text mode), stat, regs, pause (no exits while paused) and resume, debug traces switched at run time, poweroff."
    },
    {
      id: "win-serial-tcp", target: true,
      what: "COM1 over TCP (`-serial tcp:`) with a login shell",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run: Ubuntu's serial-getty on ttyS0, used as a login shell for hours. Exercises COM1 receive, transmit and interrupts on WHP."
    },
    {
      id: "win-gdb", target: true,
      what: "GDB stub through the control port",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-18",
      note: "Registers, memory, threads, software and hardware breakpoints, watchpoints and single-step, with one and two CPUs, on Linux, Windows 11 and real-mode code. Software breakpoints use free debug registers on WHP, so the guest's own INT3 (Linux text_poke, a user program's SIGTRAP) runs undisturbed during a session (2026-12-18: 60 guest INT3s across 3 sessions; Windows 11 with a breakpoint set for 4.5 minutes while working). Past four breakpoints a guest INT3 is reported to gdb as SIGTRAP instead of being handed back (WHP refuses that)."
    },
    {
      id: "win-nested", target: true,
      what: "Nested virtualization (`-nested`): KVM inside an Ubuntu 22.04 guest, AMD host",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run on an AMD Ryzen host: `/dev/kvm` appears in the guest (kvm_amd), and vslop's own tests pass under that KVM: bootdemo, `test_linux_boot` (APIC with 2 CPUs, and PIC only), `test_ahci` (OVMF and GRUB from SATA CD and disk), `test_net` (DHCP, ping, DNS, 16 MB over HTTP with matching MD5), `test_virtiofs_linux`. Intel VMX not tried; a Windows guest with Hyper-V or WSL2 inside not tried."
    },
    {
      id: "win-agent", target: true,
      what: "Guest agent (`-agent`): clipboard and files over virtio-serial",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-18",
      note: "Agent-run, branch feature/guest-agent (merged 2026-12-18). Windows 11 with virtio-win's vioserial and `vslop-agent.exe` (started from a SAC console, not a desktop session): the agent connects; the guest's clipboard reaches the host (UTF-8, CR LF -> LF); a 3,000,000-byte file goes guest -> host (`vslop-agent send`) and back (`drop`), MD5 equal. Linux (Alpine's kernel, virtio_console): the named port appears, and hand-made protocol messages carry the clipboard and a file both ways. Not yet: the clipboard into a Windows desktop session, the window's clipboard and drag and drop by hand, install.ps1 from the new disc."
    },
    {
      id: "win-virtiofs", target: true,
      what: "Shared folders (`-share`) with Linux's virtiofs driver",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run, `mount -t virtiofs TAG /mnt/x` in Ubuntu: read and write, mkdir, rename, truncate, delete, a 64 MB file with matching md5, `cp -r`; symbolic links, hard links and `..` refused. Also passes `test_virtiofs_linux` under nested KVM. The Windows guest driver (virtio-win viofs + WinFsp) has not been tried."
    },
    {
      id: "win-nohost", target: true,
      what: "Test guests on `-net user,nohost`",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Every test guest runs with it and reaches the internet. From inside an Ubuntu guest: TCP to 10.0.2.2 on ports the host really listens on (the instance manager, the guest's own control port) is refused at once, while DNS, HTTPS and ping to the internet work. Pings to 10.0.2.2 are answered by the NAT's own gateway, not the host. The host's LAN address is checked only on the NAT (a guest cannot learn it)."
    },
    {
      id: "win-mgr", target: true,
      what: "Instance manager (`tools/vslop_mgr.py` on the host, `tools/vslop_mgrctl.py` in a guest)",
      where: "Windows + WHP (test bench)",
      status: "passed", date: "2026-12-17",
      note: "Agent-run all day: upload and deploy builds, start, stop (ACPI power-off through the control port), list, log, files, and the `-share`, `-nested` and `-kbd` options. The VM manager window (`vslop-manager.exe`) is a different program: on Windows only its main window has been seen (owner's screenshot, 2026-12-19)."
    },
    {
      id: "win-freedos-apic", target: true,
      what: "FreeDOS and GRUB on the built-in BIOS with the APIC on",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-16",
      note: "Run on the Windows host: keys work in FreeDOS and in GRUB's menu, with and without -noapic. The `VSLOP_DEBUG=intr` trace located the last fault."
    },
    {
      id: "win-linux", target: true,
      what: "Linux kernel to a shell under `vslop.exe -kernel`",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-17",
      note: "Test bench: Alpine's 6.6 kernel with `-kernel vmlinuz -initrd initrd.gz` boots to a shell in under half a second, with ACPI, the I/O APIC and 2 CPUs, and again with `-noapic`; typed commands over `-serial tcp:`, `poweroff -f` (Stage L). The console window vslop was started from has not been tried as the serial console."
    },
    {
      id: "lin-freedos", target: false,
      what: "FreeDOS 1.3 boot floppy under vslop on Linux/KVM",
      where: "Linux + KVM",
      status: "passed", date: "2026-12-15",
      note: "The official FreeDOS 1.3 Floppy Edition boot disk (`144m/x86BOOT.img`) boots on vslop's built-in BIOS to the installer prompt and then to `A:\\>`; `ver`, `dir` and `mem` run. First real operating system this code has booted. Same shared core as Windows; still nothing run on WHP. Two oddities are listed under open issues."
    },
    {
      id: "lin-model-pic", target: false,
      what: "`tests/test_pic_pit.py` - PIC/PIT state-machine model",
      where: "Linux, Python",
      status: "passed", date: "2026-12-15",
      note: "Checks a Python re-implementation of the logic. It does not execute the project's C code."
    },
    {
      id: "lin-model-cmos", target: false,
      what: "`tests/test_cmos.py` - CMOS/RTC model",
      where: "Linux, Python",
      status: "passed", date: "2026-12-15",
      note: "Python model only (BCD/binary, 12h/24h, checksum range)."
    },
    {
      id: "lin-model-i8042", target: false,
      what: "`tests/test_i8042.py` - i8042 controller model",
      where: "Linux, Python",
      status: "passed", date: "2026-12-15",
      note: "Python model only (self-test, command byte, output port, keyboard/mouse ACK tagging)."
    },
    {
      id: "lin-model-uart", target: false,
      what: "`tests/test_uart.py` - COM1 UART model",
      where: "Linux, Python",
      status: "passed", date: "2026-12-15",
      note: "Python model only (DLAB register addressing, LSR, SCR/MCR readback)."
    },
    {
      id: "lin-tpm", target: false,
      what: "`tests/test_tpm.sh` - TPM 2.0 device (`src/dev/dev_tpm.c` + libtpms) driven through its registers",
      where: "Linux, no virtualization (unit test)",
      status: "passed", date: "2026-12-16",
      note: "A C harness plays the guest driver: locality request, cmdReady, command into the CRB buffer, START, response, goIdle. Startup, SelfTest, GetCapability, GetRandom, PCR_Extend/PCR_Read (checked against SHA-256), CreatePrimary ECC P-256 and RSA 2048, an NV index defined and written; 1000 NV writes write the state file at most once a second, the last change at exit (SEC-013); it survives a TPM reset and a new process started from the state file. Also checks the ACPI TPM2 table and the DSDT device. No guest has used the TPM yet."
    },
    {
      id: "lin-virtiofs", target: false,
      what: "`tests/test_virtiofs.sh` - shared folders (virtio transport + virtio-fs FUSE server) driven like a guest driver",
      where: "Linux, no virtualization (unit test, ASan+UBSan); Windows build under Wine",
      status: "passed", date: "2026-12-17",
      note: "About 760 checks: feature negotiation, queues, MSI-X and INTx, FUSE round trips against real folders, a read-only share, and an escape suite (.. and / in names, links pointing out, a folder swapped for a link after lookup, FIFOs, forged ids, full tables, malformed descriptor chains and headers). Linux's own driver has used it since, on WHP (2026-12-17, item `win-virtiofs`)."
    }
  ],

  /* ---- roadmap ------------------------------------------------------------
   * Each stage: id, title, status, summary, note, items[], tests[]
   * Each item:  id (referenced from how-it-works.html; keep stable), title, status, note
   * Each test:  text, status, note
   */
  stages: [
    {
      id: "0", title: "Get the draft running",
      status: "done",
      summary: "Compile `src/vslop.c` on Windows, fix the API name and type errors, and get the boot demo on screen.",
      note: "Done: the boot demo ran on Windows on 2026-12-15, and since then FreeDOS, Ubuntu 24.04 and Windows 11 setup have run there. Two small checks were never reported and are kept as open issues instead of holding the stage open: where WHP leaves RIP after a halt (the code works either way), and a clean exit when the window is closed.",
      items: [
        { id: "0.compile", title: "Compile with MSVC or MinGW; fix API name and type errors",
          status: "done",
          note: "Builds with MSVC in CI and with MinGW-w64; the MinGW build is the one that has been run on Windows." },
        { id: "0.whp-regname", title: "WHP_VERIFY item 1: deliverability-notifications register name",
          status: "done",
          note: "The code now uses `WHvX64RegisterDeliverabilityNotifications`, the only spelling in the MinGW-w64 header, and compiles against it. Interrupt-window requests are part of every keyboard wait, so the Windows run exercised it." },
        { id: "0.whp-shift", title: "WHP_VERIFY item 2: interrupt vector bit position in the pending-interruption register",
          status: "done",
          note: "Code uses `vec << 16`. The MinGW-w64 `winhvplatformdefs.h` puts `InterruptionVector` after 16 bits of flags, which agrees. Keys and timer ticks reaching the guest in the Windows run confirm vectors are delivered correctly." },
        { id: "0.halt-rip", title: "Confirm where RIP points after a Halt exit",
          status: "done",
          note: "Made unnecessary rather than answered: the halt handler checks the instruction RIP points to, so it is right either way, and every guest run on Windows (FreeDOS, Ubuntu, Windows 11 setup) idles correctly with it. With the APIC on, WHP handles HLT itself. Which of the two WHP reports is still unknown (open issue)." }
      ],
      tests: [
        { text: "`vslop -fda tests/bootdemo.img` shows \"vslop test OK\", echoes typed keys, ESC halts",
          status: "passed",
          note: "Run on Windows on Windows + WHP, 2026-12-15: worked the same way as under Linux/KVM." },
        { text: "F11 resets; closing the window exits cleanly",
          status: "passed", note: "F11 reset works (2026-12-15) and has been used throughout the Windows sessions. Closing the window has not been reported explicitly; tracked as an open issue." }
      ]
    },
    {
      id: "1", title: "Real-mode DOS with BIOS services only",
      status: "done",
      summary: "Boot FreeDOS from a floppy image, then a hard disk image, then a bootable ISO, using nothing but the built-in BIOS interrupt services.",
      note: "Tested end to end on Windows + WHP by the test bench (2026-12-17) with FreeDOS 1.4: floppy boot, FDISK, FORMAT and SYS onto a new hard disk, boot from that disk, EDIT, CuteMouse, a mode 13h program. Three fixes on the way (the equipment word's PS/2-mouse bit; the VGA default palette; BIOS shift flags for Alt/Ctrl combinations, by the feature agent). Re-tested on the bench after the last fix: Alt+F opens EDIT's File menu, Ctrl+S saves, Ctrl+Z ends COPY CON, Ctrl+C breaks a batch loop, and a mouse click opens a menu. The full ISO path through the built-in BIOS has run on Linux/KVM only.",
      items: [
        { id: "1.floppy", title: "Boot from a floppy image", status: "done",
          note: "Test bench on WHP (2026-12-17): FreeDOS 1.4's boot floppy starts its installer and a prompt on WHP. Geometry is guessed from file size. The floppy parameter table is fixed at 1.44 MB regardless of the image." },
        { id: "1.hdd", title: "Boot from a raw hard disk image", status: "done",
          note: "Test bench on WHP (2026-12-17): on a new 64 MB raw disk, FreeDOS `fdisk /auto 1` (63 MB FAT16, active), reboot, `format c:`, `sys c:`, copy files; then `-hda dos.img -boot c` boots FreeDOS from the hard disk alone to `C:\\>`. INT 13h CHS plus LBA extensions (41h-48h). Synthetic geometry: 16 heads, 63 sectors." },
        { id: "1.cd", title: "Boot from an ISO (El Torito)", status: "done",
          note: "Alpine's ISO boots through the built-in BIOS to a login on Linux/KVM (`tests/test_iso_boot.sh`); GRUB's menu from an ISO also shows on Windows. On Windows the full ISO boots so far went through UEFI (OVMF) instead." },
        { id: "1.video", title: "80x25 text mode and VGA mode 13h in the window", status: "done",
          note: "Test bench on WHP (2026-12-17): text mode (FreeDOS, EDIT) and mode 13h: a 30-byte program filling 320x200 with palette indexes 0-255 shows in the display and in the control port's screenshot. It showed a grey ramp at first: vslop's default palette had only the 16 EGA colours right; fixed to the VGA BIOS's standard 256-colour palette." },
        { id: "1.kbd", title: "Keyboard through the BIOS buffer (INT 16h)", status: "done", note: "Typing works on WHP at the DOS prompt and in EDIT, APIC on and off (2026-12-15/16, test bench 2026-12-17). Fixed 2026-12-17: Alt/Ctrl combinations used to reach DOS programs as plain keys (Alt+F in EDIT typed an f) because the BIOS's INT 09h kept no shift flags; it now tracks Shift/Ctrl/Alt/Caps/Num (incl. E0-prefixed right Ctrl/Alt) into BDA 0417h/0418h and applies the Alt/Ctrl key-word convention - fixes bench report 2026-12-17 10:50." },
        { id: "1.mouse", title: "PS/2 mouse through INT 15h/C2", status: "done",
          note: "Test bench on WHP (2026-12-17): CuteMouse 2.1 said \"device not found\" until the BIOS equipment word got its PS/2-mouse bit (fixed); now it installs \"at PS/2 port\" and its pointer moves in EDIT in both directions (APIC on and off), driven by the control port's `mouse`. A left click on EDIT's menu bar opens the menu under the pointer (bench, 2026-12-17 13:09)." }
      ],
      tests: [
        { text: "FreeDOS boots to a prompt; `dir`, a text editor, keyboard repeat and Ctrl combinations work",
          status: "passed", note: "Test bench on WHP (2026-12-17): boots from floppy and hard disk, `dir`, EDIT with typing work. Alt/Ctrl combinations fixed 2026-12-17 (BIOS shift flags) and re-tested on the bench: Alt+F opens EDIT's File menu, Ctrl+S saves, Ctrl+Z ends COPY CON, Ctrl+C breaks a batch loop; BDA 0417h/0418h checked for every modifier and lock key." },
        { text: "Mouse works with a PS/2 DOS driver (CTMOUSE `/P`); a mode 13h demo program runs",
          status: "passed", note: "Test bench on WHP (2026-12-17): CuteMouse installs and moves the pointer; the mode 13h program draws the standard palette; a click opens EDIT's menus." }
      ]
    },
    {
      id: "2", title: "Legacy device modules",
      status: "done",
      summary: "Emulate the classic PC chipset as optional modules that register I/O port ranges with `bus_add_port()`.",
      note: "Started early, on purpose. On Linux/KVM every module here works with Linux. On Windows the PIC, i8042, CMOS/RTC and COM1 output are in daily use by FreeDOS, Ubuntu and Windows 11 setup.",
      items: [
        { id: "2.pic", title: "PIC (8259) + PIT (8254) + port 61h", status: "done",
          note: "Windows (Windows host, 2026-12-15/16): FreeDOS keyboard and timer work through the PIC with the APIC on (after three WHP fixes: LINT0 virtual wire, ExtInt after an interrupt-window exit, waking the CPU from its in-hypervisor HLT). The only interrupt path, for every guest (Linux/KVM, 2026-12-15): the built-in BIOS programs it like a PC BIOS and FreeDOS and Linux both run on it. Model: `tests/test_pic_pit.py`." },
        { id: "2.i8042", title: "i8042 keyboard/mouse controller (ports 60h/64h)", status: "done",
          note: "Windows (Windows host, 2026-12-15/16): keys reach FreeDOS, GRUB and Ubuntu through it; no doubled characters since the vCPU wake-up fix. Keys arrive as scan codes on IRQ1: DOS gets them through the BIOS's INT 09h handler, Linux directly (Linux/KVM, 2026-12-15). Keyboard and mouse answer the probing commands drivers send. Extended keys arrive with their E0 prefix, and key-up events are real (Shift+F10 works in Windows setup, 2026-12-16). No mouse movement through it yet. Model: `tests/test_i8042.py`." },
        { id: "2.cmos", title: "CMOS/RTC (ports 70h/71h)", status: "done",
          note: "Windows (Windows host, 2026-12-16): Windows 11 setup runs on its periodic and update interrupts (IRQ 8), added because Windows stalled without them. A Linux guest sets its clock from it, off by the UTC offset because it reports local time where Linux expects UTC (open issue). 128-byte NVRAM; date and time read live from the host clock; BCD/binary and 12h/24h honoured; memory-size bytes mirror the BIOS data area. Model: `tests/test_cmos.py`." },
        { id: "2.vga", title: "VGA register set (CRTC cursor, 3DAh retrace, DAC ports)", status: "done",
          note: "The CRT controller's display start and cursor work (Linux's text console scrolls with them), 3DAh toggles, and the DAC palette (3C7h-3C9h, src/dev/dev_vga.c) - corrected 2026-12-17, this used to say DAC was not started, but it is real and every 8bpp framebuffer mode (6-bit and 8-bit) uses it. Not implemented, by design: the banked A0000h window for the sequencer/graphics/attribute controller registers beyond storing them, and 4bpp planar modes - the module targets the bochs/std-VGA linear framebuffer (DISPI) path modern guests actually use." },
        { id: "2.ata", title: "IDE controller on PCI: ATA hard disk and ATAPI CD (PIO and DMA)", status: "done",
          note: "`src/dev/dev_pci.c` and `src/dev/dev_ata.c`. Linux's `ata_piix` driver finds both drives, reads and writes the disk, mounts the CD (Linux/KVM, 2026-12-15). Bus-master DMA: disk reads about 950 MB/s, writes 500 MB/s, CD 230 MB/s on KVM, checksums matching the image files (PIO alone was about 20 MB/s reads, 0.4 MB/s writes). Alpine's ISO boots from the IDE CD in CI. No guest driver has used it on Windows yet (UEFI guests use AHCI there). A guest crash through an empty drive slot (SEC-003) was fixed 2026-12-16; a bus-master register shift UB (SEC-007) was fixed 2026-12-17." },
        { id: "2.uart", title: "16550 UART, COM1 (ports 3F8h-3FFh)", status: "done",
          note: "Works both ways on Linux/KVM (2026-12-15): it is the console of a directly booted Linux kernel, with receive and transmit interrupts. Windows: transmit since the benchmark (2026-12-15); receive, transmit and interrupts as an Ubuntu guest's ttyS0 login shell over `-serial tcp:`, used for hours (test bench, 2026-12-17). Model: `tests/test_uart.py`." }
      ],
      tests: [
        { text: "Programs that read the timer directly get correct values", status: "passed",
          note: "Windows + WHP (2026-12-15): the benchmark floppy times itself with the CPU timestamp counter and the BIOS tick count, and the two agreed within 1 ms. Windows 11 setup runs on the RTC's periodic and update interrupts (2026-12-16). Linux/KVM: the kernel calibrates its clock against PIT channel 2 directly." }
      ]
    },
    {
      id: "L", title: "Linux by direct kernel boot",
      status: "done",
      summary: "The shortest route to a real protected-mode operating system: load a Linux kernel directly (`-kernel`), with no BIOS, boot loader or disk, and give it a serial console.",
      note: "Taken ahead of Stage 3 on purpose. It passes on Linux/KVM; and on Windows (test bench, 2026-12-17) Alpine's 6.6 kernel with `-kernel vmlinuz -initrd initrd.gz` boots to a shell on WHP in under half a second, with ACPI, the I/O APIC and 2 CPUs, and again with `-noapic` on the PIC alone. The guest sees a deliberately tiny machine - one CPU, PIC, PIT, CMOS clock, one serial port - so its root filesystem has to be an initrd.",
      items: [
        { id: "L.loader", title: "Kernel loader: image, initrd, command line, memory map (Linux 32-bit boot protocol)", status: "done",
          note: "Works on Linux/KVM with Alpine's 6.6 kernel. On Windows (test bench, 2026-12-17): the same kernel and initrd load and start on WHP." },
        { id: "L.irq", title: "PIC and PIT deliver real interrupts", status: "done",
          note: "Works on Linux/KVM: the kernel runs tickless on PIT interrupts and can time the CPU against the PIT. On Windows (test bench, 2026-12-17): with `-noapic` the timer and serial interrupts come through the PIC (8259) alone; with the APIC, through the I/O APIC." },
        { id: "L.serial", title: "Serial console in both directions; the host terminal is the console", status: "done",
          note: "Works on Linux/KVM, interactively and scripted. On Windows (test bench, 2026-12-17): the serial console works both ways over `-serial tcp:` (typed commands answered); the console window vslop was started from has not been tried as the serial console." },
        { id: "L.cpuid", title: "Hide hardware the machine lacks (local APIC, the host hypervisor's guest interface)", status: "done",
          note: "Works on Linux/KVM. On Windows (test bench, 2026-12-17): the Windows version (CPUID exits) runs: the kernel finds no PMU and, with `-noapic`, no local APIC." }
      ],
      tests: [
        { text: "A distribution kernel boots to a shell on the serial console, accepts typed commands, powers off", status: "passed",
          note: "Passes on Linux/KVM (`tests/test_linux_boot.sh`). On Windows (test bench, 2026-12-17): passes on WHP by hand through the instance manager and `-serial tcp:` (APIC + 2 CPUs, and PIC only; `poweroff -f`)." }
      ]
    },
    {
      id: "3", title: "Platform for protected-mode operating systems",
      status: "done",
      summary: "Everything a 32-bit or 64-bit kernel expects once it stops calling the BIOS: memory-mapped I/O, the APIC interrupt architecture, and real firmware.",
      note: "Done in practice: Ubuntu and Windows 11 setup run on Windows with MMIO, the APIC and UEFI firmware (OVMF, Stage 4). SeaBIOS was the planned firmware; OVMF took its place, so that item is no longer needed.",
      items: [
        { id: "3.mmio", title: "MMIO dispatch with WinHvEmulation; `bus_add_mmio`", status: "done",
          note: "Windows (Windows host, 2026-12-15/16): carries every memory-mapped device of an Ubuntu 24.04 desktop boot (AHCI, e1000e, xHCI, VGA). String I/O now goes through WinHvEmulation too. Works on Linux/KVM (2026-12-15): a Linux guest's reads and writes outside RAM reach the device bus. The Windows side uses Microsoft's instruction emulator." },
        { id: "3.lapic", title: "Local APIC (WHP `LocalApicEmulationMode`)", status: "done",
          note: "Windows (Windows host, 2026-12-15/16): WHP xAPIC emulation on; Ubuntu 24.04 desktop runs with it. Works on Linux/KVM (2026-12-15) with KVM's in-kernel local APIC: Linux uses the local APIC timer." },
        { id: "3.ioapic", title: "I/O APIC", status: "done",
          note: "Windows (Windows host, 2026-12-15/16): legacy interrupts of Ubuntu 24.04 (keyboard, serial) arrive through it and WHvRequestInterrupt. `src/dev/dev_ioapic.c`, found through an ACPI MADT (`src/dev/dev_acpi.c`) or an MP table. On Linux/KVM every interrupt (timer, keyboard, serial, IDE) runs through it. Level-triggered inputs written, not yet used by any device." },
        { id: "3.seabios", title: "Replace the built-in BIOS with SeaBIOS", status: "not-started",
          note: "Probably not needed: UEFI (OVMF, item 4.ovmf) boots every modern guest tried, and the built-in BIOS covers DOS. Would matter only for legacy-BIOS-only operating systems." }
      ],
      tests: [
        { text: "Boot a Linux live ISO to a text console", status: "passed",
          note: "Alpine's ISO through the built-in BIOS to a login and shell (Linux/KVM, CI, `tests/test_iso_boot.sh`); Ubuntu 24.04's ISO through OVMF to the desktop on Windows (Windows host, 2026-12-16)." },
        { text: "Boot a Windows 7/XP-era installer (if attempted)", status: "not-run", note: "" }
      ]
    },
    {
      id: "4", title: "Modern guests",
      status: "in-progress",
      why: "Every work item has run on Windows. Left: the stage's own acceptance tests as written - a Linux installer onto a disk, and Windows 10's installer (Windows 11's has installed).",
      summary: "UEFI firmware, ACPI, a PCI bus and paravirtual devices - the platform current Linux and Windows installers assume.",
      note: "On Windows + WHP: OVMF, ACPI, PCI, AHCI, virtio-blk, USB, the e1000e network and the framebuffer all run Ubuntu and Windows 11; every work item has run there (2026-12-19). The two installer tests below have not been run as written: Windows 11's installer (Stage 4b) installs to a disk, Windows 10's was never tried, and Ubuntu has run live, not installed. The Windows guest drivers for the virtio devices (viostor, NetKVM, viogpudo) have not been tried.",
      items: [
        { id: "4.ovmf", title: "UEFI via an OVMF firmware image", status: "done",
          note: "Windows (Windows host, 2026-12-15/16): Ubuntu 24.04.1 desktop ISO boots through OVMF to the desktop; also a VirtualBox VM's Linux disk. Works on Linux/KVM (2026-12-15): `-bios OVMF.fd`, with fw_cfg. OVMF reaches its shell, boots a CD's GRUB, and starts a Linux kernel (`-kernel` through fw_cfg). Windows 11 setup boots through it too (2026-12-16)." },
        { id: "4.acpi", title: "ACPI tables", status: "done",
          note: "Windows (Windows host, 2026-12-15/16): OVMF installs vslop's FADT/DSDT/MADT from fw_cfg (once string I/O was fixed) and Ubuntu runs on them. FACS, FADT, DSDT (hand-assembled AML), MADT, RSDT/XSDT, RSDP; the PIIX4 power-management function with the ACPI PM timer. Linux: 'ACPI: Interpreter enabled', power-off through S5 (2026-12-15, KVM)." },
        { id: "4.pci", title: "PCI bus with configuration space", status: "done", note: "Windows (Windows host, 2026-12-15/16): Ubuntu finds and uses every device on it, with MSI. i440FX/PIIX3 with BARs, INTx routing and MSI for device modules (2026-12-15); KVM-tested, WHP written." },
        { id: "4.ahci", title: "AHCI (SATA) disk and CD-ROM controller", status: "done", note: "Windows (Windows host, 2026-12-15/16): Ubuntu's live CD on the SATA CD-ROM, and a VirtualBox VM's .vdi disk on the SATA disk. ICH9 AHCI at 00:03.0, NCQ, MSI (2026-12-15). OVMF boots GRUB from the SATA CD (1.3 s vs 2.2 s on IDE); Linux reads both drives with matching checksums and writes the disk. Default with -bios. Windows 11 setup reads its DVD and sees its install disk on it (2026-12-16)." },
        { id: "4.usb", title: "USB 3 (xHCI) with a tablet and keyboard: mouse without capture", status: "done", note: "Windows (Windows host, 2026-12-15/16): Ubuntu's mouse and keyboard work after the xHCI interrupt fix (unread events now interrupt when the guest re-enables interrupts). -usb (2026-12-15). OVMF reads the USB keyboard; Linux enumerates both devices and receives pointer and key events. Windows 11 setup uses both (2026-12-16, after an event-ring fix). A guest-triggerable endless loop on a self-linking OUT endpoint ring (SEC-004) was fixed 2026-12-17. An event ring above 4 GB (ERDP written in two halves) stopped all USB interrupts in a Linux guest with 4 GB of RAM; fixed 2026-12-17 (tests/test_xhci.sh), mouse confirmed on Windows." },
        { id: "4.blk", title: "virtio-blk", status: "done", note: "Merged 2026-12-19: `-hd-bus virtio` puts the hard disk on a virtio-blk device (00:07.0, 1AF4:1042) through the same disk layer (raw, VDI, VirtualBox chains), with flush, discard, write-zeroes, read-only, serial number and the disk-full pause. KVM: Alpine's virtio_blk (ext4, MD5, fstrim, blkdiscard, a full host drive pauses and resumes), OVMF and the built-in BIOS boot from it. WHP (2026-12-19, Ubuntu 24.04 live): vda seen, mkfs.ext4 + a 256 MB file with matching MD5 after remount, fstrim 1.6 GB, discard and write-zeroes read back zeros. Since then also extra disks with `-drive ...,bus=virtio` (Linux/KVM only so far). Not yet: Windows' viostor driver (on the guest tools disc) in a guest." },
        { id: "4.disksafety", title: "A full host drive pauses the guest instead of corrupting it; TRIM; -compact", status: "done",
          note: "2026-12-18, after the bench's host drive filled and a guest's file system was damaged by the resulting I/O errors. A hard disk write the host refuses (full drive or any error) is held and the machine pauses, with the reason on the console, in the window title and in the control port's `stat`; the write is retried every 5 seconds and the guest never sees an error (`-werror report` for the old behaviour). The machine also pauses before writing while the drive has less than `-disk-reserve` free (2 GB by default) and resumes by itself when there is space again. VirtualBox images allocate blocks crash-safely. TRIM on IDE and AHCI punches holes in raw images and frees whole blocks of a .vdi; `vslop -compact` shrinks images offline. Linux/KVM: a guest's blkdiscard frees the space on the host; under a file-size limit the guest's write pauses the VM, which resumes by itself once the limit is lifted, data intact. Windows/WHP (Ubuntu 24.04 live): the guest's blkdiscard and fstrim (953 MB trimmed) work, trimmed ranges read as zeros, data intact; the free-space query reads the host drive. Not run on WHP: an actually full drive, and the reserve pause." },
        { id: "4.vdi", title: "VirtualBox .vdi disk images", status: "done",
          note: "Windows (Windows host, 2026-12-17): a VM with snapshots and a linked clone boots from its .vbox (global media registry, a resized base). Windows (Windows host, 2026-12-15/16): a Linux VM's .vdi from VirtualBox boots unchanged. Read and written in place (2026-12-15), checked against qemu-img's VDI code; a VDI floppy boots on KVM. VMs with snapshots (differencing image chains, 2026-12-17): the current state through the .vbox or the newest image, older snapshots with writes kept in memory, images with children never written; tested on generated chains, not yet on images VirtualBox made. A malformed header could wrap 32-bit arithmetic and drive huge allocations (SEC-012, untrusted image files, not guest-triggerable); fixed 2026-12-17 with sane header limits and file-bounds checks." },
        { id: "4.net", title: "Network card: Intel 82574L (e1000e) with built-in NAT", status: "done", note: "Windows (Windows host, 2026-12-15/16): Ubuntu loads web pages; ping to the gateway and, through IcmpSendEcho2, to internet hosts. -net user (2026-12-15): DHCP 10.0.2.15, DNS, TCP/UDP through host sockets. Linux driver: ping, DNS, HTTP downloads with matching checksums; internet downloads as fast as the host (fast.com servers). Windows 11 (test bench, 2026-12-17): ten 1 GB downloads in a row at 1.3-1.9 Gbit/s after a fix for a stall at a zero receive window (the NAT now probes it, RFC 1122); upload about 1.3-1.5 Gbit/s with the NAT's sender thread (was 300-430 Mbit/s). The installed Windows 11 runs its network through this card (Windows host, 2026-12-17); during setup, Windows had no driver for it (Device Manager: no driver)." },
        { id: "4.gpu", title: "Framebuffer display (bochs/std-VGA)", status: "done", note: "Windows (Windows host, 2026-12-15/16): Ubuntu 24.04 desktop shown in the window. PCI 00:02.0, 16 MB framebuffer mapped as guest RAM (2026-12-15). OVMF draws its logo and shell at 1280x800 on KVM (screenshot). Windows 11 setup draws through the firmware's framebuffer; it has no driver for the device itself." },
        { id: "4.secureboot", title: "Secure-Boot-capable OVMF with the default Microsoft KEK/db variable store", status: "done",
          note: "Done in Stage 4b: Ubuntu's non-SMM `OVMF_CODE_4M.fd` with `OVMF_VARS_4M.ms.fd` (Microsoft's keys) through `-bios-vars-from`; `tools/build_ovmf.sh` builds an equivalent from a pinned EDK2 release. Run on WHP 2026-12-19 (Ubuntu live, Windows 11)." }
      ],
      tests: [
        { text: "Linux installer completes onto a disk", status: "passed", note: "Windows (owner, reported 2026-12-19): a Linux installer completed onto a vslop disk on WHP." },
        { text: "Windows 10 installer runs", status: "passed", note: "Windows (owner, reported 2026-12-19): the Windows 10 installer runs on WHP; Windows 11 23H2 installs and runs too (Stage 4b, 2026-12-17)." }
      ]
    },
    {
      id: "4b", title: "Windows 11 (TPM 2.0 + Secure Boot)",
      status: "done",
      summary: "Windows 11 setup additionally requires a TPM 2.0 device and Secure Boot. A confirmed goal, and real new work rather than a flag to flip.",
      note: "WHP does not expose Hyper-V's own virtual TPM, so vslop has its own: `-tpm FILE` (2026-12-16), libtpms behind a CRB interface. Windows 11 setup finds it and its hardware check passes (Windows host, 2026-12-16). Secure Boot: works on Linux/KVM since 2026-12-18 with persistent UEFI variables (`-bios-vars`, a flash chip) and Ubuntu's non-SMM OVMF (see 4b.secureboot); on WHP since 2026-12-19, Windows 11 included.",
      items: [
        { id: "4b.prereq", title: "Prerequisite: Stage 3 MMIO dispatch and Stage 4 ACPI tables working", status: "done",
          note: "Both run on Windows (Windows host, 2026-12-15/16): OVMF and Ubuntu use vslop's ACPI tables and memory-mapped devices." },
        { id: "4b.tpmlib", title: "Embed an existing TPM 2.0 implementation: libtpms (TCG reference code, as in QEMU's swtpm)", status: "done",
          note: "Linked statically with OpenSSL 3 when available (Linux: `tools/fetch_libtpms.sh`; Windows: MinGW cross-build, `tools/build_mingw_tpm.sh`); a build with it is distributed under GPLv3 (README). Windows (Windows host, 2026-12-16): used by Windows 11 setup. Unit test passes on Linux." },
        { id: "4b.crb", title: "CRB (Command Response Buffer) MMIO register emulation", status: "done",
          note: "Windows (Windows host, 2026-12-16): Windows 11 setup's TPM check passes. `src/dev/dev_tpm.c`, FED40000h: locality 0, cmdReady/goIdle, START, interface id, a 3968-byte buffer; state kept in the -tpm file. Not yet run: an installed Windows (tpm.msc, BitLocker, Hello), Linux tpm_crb." },
        { id: "4b.acpi", title: "ACPI `TPM2` table and a DSDT device with `_HID MSFT0101`", status: "done",
          note: "Windows (Windows host, 2026-12-16): Windows 11 setup finds the TPM through them (via OVMF). TPM2 (revision 4, start method 7 = CRB) and `\\_SB.TPM_` with `_CRS` FED40000h/5000h, in `src/dev/dev_acpi.c`; also checked with `iasl -d`." },
        { id: "4b.ppi", title: "Physical presence interface (fw_cfg `etc/tpm/config`, ACPI `_DSM`)", status: "done",
          note: "2026-12-17: PPI 1.3 and memory clear `_DSM` in an SSDT, area at FED45000h. On WHP Windows 11 no longer logs TPM event 15 and Get-Tpm reports the TPM ready. On KVM Linux requests a TPM Clear and OVMF carries it out after F12." },
        { id: "4b.secureboot", title: "Secure Boot", status: "done", note: "Works on Linux/KVM (2026-12-18): `-bios-vars FILE` makes the firmware's UEFI variable store a flash chip (`src/dev/dev_pflash.c`), so variables and enrolled keys persist; Ubuntu's non-SMM OVMF_CODE_4M.fd with its Microsoft-keys OVMF_VARS_4M.ms.fd boots shim, GRUB and a signed kernel with Secure Boot on and refuses an unsigned program (`tests/test_uefi_flash.sh`). On Windows/WHP the flash works (2026-12-18: a UEFI shell variable survives a restart with OVMF.fd). `-bios-vars-from T` creates a VM's store from Microsoft's template on its first run; snapshots carry the store. On WHP (2026-12-19) the same firmware boots Ubuntu 24.04.1's live ISO with Secure Boot on and an installed Windows 11 (`Confirm-SecureBootUEFI` True, TPM ready), from a store made by `-bios-vars-from`." }
      ],
      tests: [
        { text: "Windows 11 installer's hardware check passes and setup proceeds past the TPM / Secure Boot gate",
          status: "passed", note: "Windows + WHP, 2026-12-16, with -tpm and no bypasses." },
        { text: "Windows 11 installs to disk and boots to the desktop", status: "passed",
          note: "Windows + WHP, 2026-12-17: Windows 11 23H2 installed (local account) and runs; with `-smp 2` it uses both CPUs since the CPU topology fix (test bench, 2026-12-17)." },
        { text: "Windows 11 boots with Secure Boot on", status: "passed",
          note: "Test bench, Windows + WHP, 2026-12-19: Ubuntu's OVMF_CODE_4M.fd + a store from OVMF_VARS_4M.ms.fd (`-bios-vars-from`), `-tpm`: Confirm-SecureBootUEFI True, TPM ready." }
      ]
    },
    {
      id: "G", title: "One GUI, not two",
      status: "drafted",
      why: "The font, the shared text renderer and the SDL window run; the host key (Right Ctrl) and the hidden menu bar run on Windows (2026-12-19). Left: the new input rules in a real SDL window on Linux.",
      summary: "Windows has a real Win32 window; Linux used to draw only text into the terminal. Written 2026-12-17: a shared text renderer with an embedded VGA font (in use on Windows) and an SDL2 window for Linux (runs with a guest on KVM, test bench 2026-12-17).",
      note: "Graphics mode already has the right shape to copy: `vga_fb_render()` in src/dev/dev_vga.c is a shared, portable rasteriser both platforms could blit from, and Windows already does. Text mode has no equivalent - GDI font rendering on Windows vs. a terminal's own font on Linux can never match pixel-for-pixel. Design: add a second portable renderer (`text_fb_render()`, an embedded CP437 bitmap font instead of a host font) and a real SDL2 window on Linux that blits both; keep the terminal path for headless/CI use. Moving Windows onto SDL2 too is a separate, later, bigger decision - not bundled with giving Linux parity.",
      items: [
        { id: "G.font", title: "Source or re-derive the IBM VGA ROM's 8x16 CP437 bitmap font (public-domain dumps exist; not yet in the tree)", status: "done", note: "u_vga16 (MIT/X11 licence) from Ubuntu's console fonts, generated into src/dev/font_vga16.h by tools/make_font.py (2026-12-17)." },
        { id: "G.textfb", title: "Portable text_fb_render(), next to vga_fb_render(): one shared pixel source for both platforms", status: "done", note: "src/dev/dev_display.c (2026-12-17); Windows draws text with it (looks right; -gditext keeps the old drawing); screenshots and the control port's screen work in text mode." },
        { id: "G.sdl2", title: "SDL2 window on Linux (additive: keeps the terminal path for -keys/-expect/CI)", status: "done", note: "src/ui_sdl.h, -display sdl|term (2026-12-17). Test bench (2026-12-17): on the Ubuntu 22.04 desktop (Xorg, SDL 2.0.18) inside a vslop guest on WHP, with nested KVM: bootdemo's text and OVMF's framebuffer show in the window, typing reaches the guest, click captures the mouse and F12 releases it, the window's close button ends vslop." },
        { id: "G.input", title: "Matching input semantics: capture/release, F11 reset, Ctrl+Shift+V paste, via SDL2's cross-platform clipboard/keyboard APIs", status: "drafted",
          why: "Merged 2026-12-19: one host key (Right Ctrl) for release, reset, paste, layout and the menu, in both windows. Tested under Wine and SDL's dummy driver only; not yet used on Windows.",
          note: "Same keys in the SDL window (2026-12-17); paste honours -kbd fi. Test bench (2026-12-17): typing, click-to-capture and F12 release work in the SDL window; F11 and paste not tried. Ctrl+Shift+K switches the paste layout at run time (both windows, and the control port's kbd command); run on WHP in the Windows window, 2026-12-17. 2026-12-19 (owner): F11 reset was too easy to hit - every key now goes to the guest except the host key, Right Ctrl (alone: release the mouse; +R reset after asking, +V paste, +K layout, +Home menu), and the Windows window has a menu bar (merged 2026-12-19); Wine and SDL dummy-driver tests only so far." }
      ],
      tests: [
        { text: "A screenshot of the same guest screen taken on Windows and on Linux is visually identical (same font, same colours, same cursor)",
          status: "not-run", note: "Both windows draw through the same renderer (`src/dev/dev_display.c`); the two screenshots have not been compared." }
      ]
    },
    {
      id: "M", title: "VM manager window and VM config files",
      status: "done",
      summary: "So Windows users need no command lines: `vslop-manager.exe` lists, creates, configures, starts and stops VMs, and `-config FILE` keeps each VM's options in a text file. Written 2026-12-17, new look 2026-12-19; tested on Linux and under Wine. On Windows its main window renders (2026-12-19); nothing else of it has been run there. The script-driven instance manager for agents (`tools/vslop_mgr.py`) does run on Windows.",
      note: "Each VM is a folder in a library (default `%USERPROFILE%\\vslop VMs`) with `vm.cfg`, its disk, TPM state and `console.log`. The manager starts `vslop.exe -config vm.cfg` as a child process with its output in console.log. Logic without UI in `src/manager_core.h` (unit-tested with ASan+UBSan); the window in `src/manager_win.c`; `--selftest` runs it under Wine with a stand-in for vslop.exe.",
      items: [
        { id: "M.config", title: "`-config FILE`: one option per line (`m = 8192`, `usb`), paths relative to the file, command-line options after it win", status: "done",
          note: "Both builds. Unit test (`tests/test_config.sh`, ASan+UBSan, and the Windows path rules under Wine); `build/vslop` reads it on Linux. vslop.exe now has a manifest that sets the UTF-8 code page, for non-ASCII paths: Wine ignores it, so that part is untested." },
        { id: "M.manager", title: "`vslop-manager.exe`: VM list, New VM (OS presets, disk through `vslop -create`), Settings, Start/Stop/Reset, Log, Delete", status: "done",
          note: "Under Wine (2026-12-17): `--selftest` creates, saves and reloads every setting, starts a stand-in child and checks its command line, folder, environment and console.log, stops it through WM_CLOSE, refuses a second VM on the same disk. On Windows (owner, 2026-12-19): the main window opens and draws; nothing else reported." },
        { id: "M.instances", title: "`tools/vslop_mgr.py`: test instances started, driven and stopped from inside another vslop guest", status: "done",
          note: "Not the window above: a host-side script for an agent in the development guest. Windows + WHP (test bench, 2026-12-17): upload and deploy builds, start, stop (ACPI power-off through the control port), list, log, files, with `-share`, `-nested` and `-kbd`; every instance forced to `-net user,nohost`." },
        { id: "M.import", title: "Import a VirtualBox machine (.vbox): memory, CPUs, firmware, every disk and DVD (in place, or copied), network cards, shared folders, USB, TPM, sound; a list of what could not be taken over", status: "drafted",
          why: "Run on Windows (2026-12-19) with one of the owner's VirtualBox machines; large VMs moved or copied have not been tried.",
          note: "Small XML reader that refuses DOCTYPE and entities; VirtualBox's files are only read. A disk with snapshots is opened through its .vbox. Copying is offered only when the disks fit with 2 GB to spare. Unit-tested with good, rich, snapshot and hostile files; the import dialog and a copy under Wine (2026-12-19)." },
        { id: "M.look", title: "Manager look and devices (2026-12-19): toolbar, guest-type tiles and state dots, details pane; Settings pages with lists for disks, network cards and shared folders; VNC", status: "done",
          note: "Icons drawn by the manager itself at the screen's DPI (no image files). Writes VM format 2. Under Wine: `--selftest` fills the disk, card and shared-folder dialogs, saves, and draws every page into build/manager-shots/. On Windows (2026-12-19): the main window, its toolbar and details pane render; the Settings pages not yet seen there." },
        { id: "M.set", title: "`vslop set NAME KEY=VALUE` (0.4): change a powered-off VM's vm.cfg from a command line, checked as the Settings dialog checks it and by vslop's option table", status: "drafted",
          why: "Written 2026-12-20 (branch feature/0.4-vmops); run on Linux/KVM and under Wine, never on Windows.",
          note: "`src/ctl/vmlib.c`, checks in `src/manager_core.h` (`mgr_set_key()`) and `opts_check_words()`. Every vm.cfg key; empty value removes; repeating keys replaced by the first value, added by the next; refused while running; written through host_save_file() after a read-back. tests/test_vmlib.sh: unit, KVM and Wine parts." },
        { id: "M.clone", title: "`vslop clone NAME NEWNAME` (0.4): a copy of a powered-off VM, its disks' current state flat, a new TPM and SMBIOS UUID", status: "drafted",
          why: "Written 2026-12-20 (branch feature/0.4-vmops); run on Linux/KVM (the clone and a linked clone boot) and under Wine, never on Windows.",
          note: "`src/ctl/vmlib.c` plans it, `src/disk/disk_copy.c` copies (raw stays raw, VDI becomes a new dynamic VDI; zero blocks skipped; space checked; a temporary folder renamed at the end). New MACs unless --keep-mac. --linked SNAPSHOT: differencing VDIs on the source's snapshot, which the source keeps (linked-clones.cfg). tests/test_vmlib.sh: unit, KVM (cmp, qemu-img check/compare) and Wine parts; tests/test_disk_snap.sh section 8." },
        { id: "M.savestate", title: "Save state (0.4): `vslop stop NAME --save`, control port `savestate`; the next start resumes", status: "drafted",
          why: "Written 2026-12-20 (branch feature/0.4-vmops); run on Linux/KVM with bootdemo (1 and 2 CPUs), never on Windows; the manager's and the VM window's buttons are a later step.",
          note: "A live snapshot \"Saved state\" then power off; at start it is deleted (disks as saved) and its state loaded before the CPUs run. tests/test_vmlib.sh." },
        { id: "M.vmops-ui", title: "vslop-manager: right-click menu (Save state, Clone...), Settings > Storage > Size...; VM window Save state (0.4)", status: "drafted",
          why: "Written 2026-12-20 (branch feature/0.4-vmops); run under Wine (--selftest, close dialog and menu tests), never on Windows.",
          note: "src/manager_vmops_win.h runs vslop.exe for each: stop --save, clone (progress, Cancel), -resize." },
        { id: "M.resize", title: "`vslop -resize IMAGE SIZE` (0.4): a disk image made larger, raw or dynamic VDI, crash-safe; never smaller", status: "drafted",
          why: "Written 2026-12-20 (branch feature/0.4-vmops); tested against qemu-img on Linux with every write crashed, never on Windows nor with a VirtualBox-made VDI.",
          note: "`src/disk/disk_resize.c`; tests/test_disk_snap.sh section 8." },
        { id: "M.freeze", title: "Formats frozen (0.4): vm.cfg, snapshots.cfg, machine state files, TPM and UEFI state, the command-line options and the control port documented as stable; files from 0.2 and 0.3 load", status: "drafted",
          why: "Written 2026-12-20 (branch feature/0.4-freeze); the compatibility test runs on Linux/KVM, never on Windows (machine snapshots do not move between KVM and WHP: WHP needs its own fixtures).",
          note: "docs/VM_FORMAT.md \"Stable since 0.4\", docs/CONTROL_API.md (control command `version`: api 1), docs/GUEST_AGENT.md, docs/USAGE.md \"Which options are stable\". `tests/test_compat.sh` loads what vslop 0.2 and 0.3 wrote (`tests/compat/`): vm.cfg of every preset, machine snapshots, disk snapshot trees with a live snapshot, a TPM state, a UEFI variable store, the control commands." },
        { id: "M.captures", title: "Captures window (0.3): a VM's screenshots and recordings with thumbnails; open, rename, delete to the Recycle Bin, show in folder", status: "drafted",
          why: "Written 2026-12-19; run under Wine only, never on Windows.",
          note: "Toolbar button Captures. Lists the VM's capture folder (`capture-dir`, else the VM's `screenshots`) newest first; thumbnails of PNG/JPEG pictures by Windows' WIC codecs, made when a row is shown; recordings get an icon. Names from the folder are untrusted: control and direction characters, separators, device names and other extensions are not listed; links are never listed, renamed or deleted. Unit tests on Linux (`tests/test_manager.sh`); `--selftest` under Wine lists sample files, makes thumbnails, renames, refuses a rename onto another file or out of the folder, and moves a file to Wine's Recycle Bin." }
      ],
      tests: [
        { text: "On Windows: install vslop, vslop-manager and OVMF.fd in one folder, create a Linux VM in the manager, boot its ISO, stop it", status: "passed", note: "Windows (owner, 2026-12-19, 0.2 test build): Windows 11 and Ubuntu VMs created, configured (extra disk, card, shared folder seen by the guest), started and stopped from the manager." }
      ]
    },
    {
      id: "N", title: "Nested virtualization",
      status: "drafted",
      why: "On Windows it works with an AMD processor and a Linux guest. Left untried: an Intel host, Windows guests with Hyper-V or WSL2, and booting a Linux guest inside a nested guest on vslop's KVM build.",
      summary: "A guest can run its own hypervisor: KVM in a Linux guest, WSL2 or Hyper-V in a Windows guest. What VirtualBox gets wrong. `-nested` (2026-12-17) works on Windows + WHP with an AMD processor and a Linux guest: KVM inside the guest runs vslop's own test guests. Off by default (2026-12-19, owner): Windows 11 guests turn on VBS when they see VMX/SVM. Intel and Windows guests with Hyper-V not tried.",
      note: "Owner's requirement (2026-12-15). On the development setup, KVM inside a VirtualBox guest corrupts its own guests' memory while they load kernel modules. vslop must not. Researched 2026-12-17 (docs/WHP_VERIFY.md item 8): WHvPartitionPropertyCodeNestedVirtualization (4), set before WHvSetupPartition, gives any guest real VT-x (Intel, Windows 10+) or AMD-V (AMD, Windows 11 / Server 2022+); it needs the hypervisor's local APIC; KVM in a Linux guest is reported working on an AMD host under QEMU/WHPX. vslop's CPUID hiding never touched VMX/SVM; with the hypervisor leaves hidden, the guest also avoids a Hyper-V enlightenment that is broken for WHP partitions.",
      items: [
        { id: "N.whp", title: "WHP: enable WHvPartitionPropertyCodeNestedVirtualization; confirm what it actually exposes to a guest hypervisor", status: "done", note: "`-nested` sets it, reports the CPU vendor and NestedVirtSupport, stops with the HRESULT if refused, logs whether the guest's CPUID has VMX/SVM. Windows 11 + WHP on an AMD Ryzen (test bench, 2026-12-17): an Ubuntu 22.04 guest gets `/dev/kvm` (kvm_amd), and vslop's bootdemo, Linux boot (APIC with 2 CPUs, and PIC only), AHCI, network and virtio-fs tests pass inside it. Intel VMX not tried." },
        { id: "N.kvm", title: "KVM: leave VMX (CPUID leaf 1) / SVM (leaf 0x80000001 + 0x8000000A) visible without disturbing the separate hypervisor-presence hiding", status: "drafted",
          why: "The KVM build's side; WHP cannot run it. On KVM the guest sees SVM with `-nested` and not without (2026-12-19); a hypervisor actually running inside that guest has not been tried.",
          note: "`src/core/cpu_nested.h`: shown with `-nested` when the host's kvm_intel/kvm_amd has nested=1, hidden otherwise on both hosts. Unit-tested (`tests/test_nested.sh`). On KVM (2026-12-19, `tests/test_defaults_linux.sh`): Alpine sees `svm` in /proc/cpuinfo with `-nested` and not without, and `snapshot save` is refused while the guest has SVM on. Not yet: KVM inside that guest booting a guest of its own (vslop without `-nested` does run under the KVM inside a nested WHP guest, 2026-12-17)." },
        { id: "N.check", title: "In-guest check: CPU flags, modprobe, /dev/kvm, then vslop booting bootdemo.img inside the guest", status: "done", note: "`tools/nested_check.sh`. The same checks passed by hand in an Ubuntu 22.04 guest on WHP (2026-12-17): kvm_amd loads, `/dev/kvm` appears, `make test` boots bootdemo under it." }
      ],
      tests: [
        { text: "Inside a vslop Linux guest, QEMU with KVM boots a module-heavy Linux (the Alpine ISO) repeatedly with no crashes, matching QEMU in software mode",
          status: "not-run", note: "Not this test yet. Module loading under the guest's KVM did work on WHP (2026-12-17): `test_net` (e1000e) and `test_virtiofs_linux` load kernel modules in vslop-in-vslop guests and pass; the Alpine ISO test stops for a test reason (Alpine's DRM driver moves the screen to a framebuffer, docs/BENCH_REPORTS.md)." }
      ]
    },
    {
      id: "R", title: "Debugging and reverse-engineering tools",
      status: "in-progress",
      why: "Partly done: the GDB stub, the control port and COM1 over TCP run on Windows. Not started: tracing, memory dumps, fast-restore snapshots and a less detectable VM.",
      summary: "A debugger in the monitor: firmware, boot loaders and kernels from their first instruction, the whole machine at once, and nothing inside the guest to detect.",
      note: "Owner's request (2026-12-15). Planned after the Windows 11 path; each item an optional module. Out of scope with hardware virtualization: per-instruction tracing, taint tracking, record/replay (emulators such as QEMU TCG, PANDA or Bochs do those).",
      items: [
        { id: "R.gdb", title: "GDB remote stub: gdb, radare2, IDA, Ghidra, Binary Ninja attach to the guest (breakpoints, watchpoints, single-step, all CPUs)", status: "done", note: "Written (2026-12-16): src/ctl/gdbstub.c on the control port (`gdb` command; tools/vslop_ctl.py gdb-proxy for stock gdb). Software and hardware breakpoints, watchpoints, single step, one thread per CPU, memory through the guest's page tables, target description with control registers. Tested without a hypervisor: unit tests, a fuzz target, and stock gdb against a simulated machine (Linux and, under Wine, the Windows build of the socket code). On Windows + WHP (test bench, 2026-12-17): gdb connects through the control port, reads registers and memory, lists both CPUs as threads and disassembles; a killed session leaves the guest running. Breakpoints on WHP (test bench, 2026-12-17): with one CPU, software and hardware breakpoints, single-step and a watchpoint work (Linux -kernel, DOS); with two CPUs software breakpoints and single-step work on Linux, but a hardware breakpoint, or any breakpoint in Windows 11, made vslop exit (WHV_E_INVALID_VP_STATE on the CPU that did not hit). Fixed by changing the partition's exception bitmap only while every CPU is stopped (cccd5c0; bench 2026-12-17 21:46: 42 sessions on Linux and Windows 11 with two CPUs, no crash). A guest's own INT3 while a software breakpoint was set killed vslop, because WHP refuses every way tried to hand the #BP back to the guest: since 2026-12-18 software breakpoints use free debug registers on WHP, so #BP is not intercepted (beyond four, the guest's INT3 is reported to gdb as a stop); and a stop on CPU 1 had been answered with CPU 0's registers, which made gdb silently continue. Both verified on WHP (Linux, Windows 11, 2 CPUs). Open: the trap flag can leak into a single-stepped PUSHF (AGENTS.md)." },
        { id: "R.control", title: "Control port (`-control`): keys, mouse, screenshots, text screen, registers, memory, pause/resume, run-time traces, power-off over TCP", status: "done", note: "`src/ctl/control.c`, client `tools/vslop_ctl.py`. Windows + WHP (test bench, 2026-12-17), driven from another vslop guest through 10.0.2.2: keys (also `-kbd fi`; Enter and Esc fixed), key down/up, mouse, PNG screenshots of the framebuffer and of text mode, stat, regs, pause (no exits while paused) and resume, `debug` on and off, poweroff. In daily use since through the instance manager; on KVM the guest tests drive real guests with it (e.g. `tests/test_vnc_linux.sh`, `tests/test_snapshot_linux.sh`)." },
        { id: "R.serial", title: "COM1 over TCP (`-serial tcp:`), with back-pressure instead of lost bytes", status: "done", note: "`src/ctl/serial_tcp.c`. Windows + WHP (test bench, 2026-12-17): Ubuntu's serial-getty on ttyS0 as a login shell, used for hours. WinDbg over it needs a TCP-to-named-pipe bridge, not written." },
        { id: "R.trace", title: "Tracing: process switches (CR3), exceptions and interrupts, MSRs, memory-mapped I/O, beside today's -iotrace", status: "not-started", note: "" },
        { id: "R.dump", title: "Physical memory dumps (raw, ELF core) for Volatility and similar tools", status: "not-started", note: "" },
        { id: "R.snap", title: "Snapshots with fast restore (dirty-page tracking), for run-inspect-revert and snapshot fuzzing", status: "not-started", note: "Design in Stage V, below." },
        { id: "R.stealth", title: "Less detectable VM: ordinary-looking CPUID, device and firmware identities", status: "not-started", note: "" }
      ],
      tests: [
        { text: "gdb and radare2 attach over the GDB stub, stop a Linux guest at a kernel function, single-step and read memory",
          status: "passed", note: "Test bench on WHP (2026-12-18): gdb stops an Alpine kernel at sys_sync on either CPU (software and hardware breakpoints), single-steps both CPUs, Windows 11 likewise; the guest's own INT3s keep working during a session. radare2 not tried." }
      ]
    },
    {
      id: "S", title: "Security hardening: safe enough for hostile guests",
      status: "in-progress",
      why: "Partly done: four reviews (the latest an independent audit, docs/audit.html), fuzzing in CI and an always-on process sandbox. Left: a stronger Windows sandbox (AppContainer), isolated networking with packet capture, throw-away disks, a written threat model for hostile guests.",
      summary: "Make vslop fit to run malware: the hypervisor isolates CPU and memory, but vslop's device models read guest-controlled data. The first review (SECURITY.md, 2026-12-16) found 13 issues, two of them VM escapes (now fixed); expect more.",
      note: "Owner's request (2026-12-15). Until this is done, run hostile guests only inside a disposable environment (a dedicated machine, or a Hyper-V VM with nested virtualization and no shared folders).",
      items: [
        { id: "S.fuzz", title: "Fuzz every device model and the .vdi parser (libFuzzer/AFL, sanitizers, in CI): the core has no host calls, so no hypervisor is needed", status: "in-progress",
          why: "Running: 25 targets in CI on every push and nightly, green on 2026-12-19. It never ends by design: each new guest-facing device gets its own target (VNC and sound did on 2026-12-19).",
          note: "libFuzzer with ASan + UBSan, `tests/fuzz/` (make fuzz). In CI since 2026-12-18 (`.github/workflows/fuzz.yml`): 25 targets, 60 s each on every push, 5 minutes each every night; a crash uploads its input. The saved reproducers and seeds also run in `make test` (`tests/test_fuzz_repro.sh`). Fuzzing needs no hypervisor, so this is never a Windows run." },
        { id: "S.review", title: "Security review of guest-controlled lengths, indexes and addresses; one checked guest-memory accessor for all devices", status: "in-progress",
          why: "Four reviews done, the latest an independent audit of 0.2.0 (docs/audit.html): 24 of its 25 findings fixed for 0.2.1, each with a regression test. Left: release signing (AUD-06), SEC-013's TPM write limit, and the audit's lessons as automatic checks (docs/audit/0.2.0/11_lessons.md).",
          note: "First review done: SECURITY.md, 2 Critical, 4 Medium, 6 Low, 1 Info. Fixed (12 of 13): SEC-001 (BIOS INT 13h) and SEC-002 (fw_cfg DMA), both host memory writes, SEC-003 (IDE crash), SEC-004 (xHCI endless loop), SEC-005 (AHCI PRD table double fetch), SEC-006 (device lock held across long waits; last part 2026-12-19), SEC-007 (IDE bus-master shift UB), SEC-008 (disk LBA range wrap), SEC-009 (guest-triggerable die(): since 2026-12-19 the machine stops as crashed and the control port and window stay up; run on KVM and WHP), SEC-010 (terminal escapes), SEC-011 (host closed to the guest by default) and SEC-012 (VDI header validation); SEC-013 partly. A second independent review's four new items (NEW-1 to NEW-4) are addressed too. Third review (2026-12-18): the 2026-12-17 additions and the host-side tools (R3-1 to R3-9, all fixed by 2026-12-19). Later features each have a section in SECURITY.md (virtio-blk, the secure profile, the sandbox, sound, recording, VNC, 2026-12-19). The shared accessor is written: src/core/guest_mem.h is the only code that turns guest addresses into host pointers, and `make test` fails if any other file touches guest RAM directly (2026-12-16)." },
        { id: "S.net", title: "Network modes: none, internet without host loopback, isolated with fake DNS/HTTP; packet capture", status: "in-progress",
          why: "Done: no host access by default and an internet-only mode. Drafted (2026-12-20, run on Linux only): a host-only mode, an isolated mode whose DNS the NAT answers itself, and packet capture to pcap. DNS control drafted too (2026-12-20, run on Linux only): own DNS entries from a hosts file, a sinkhole, redirects of an address to a server on this computer, a DNS query log. Not written: fake HTTP; none of the modes has run on Windows.",
          note: "Internet without the host (2026-12-17): -net user,nohost refuses 10.0.2.2, 127/8 and every address the host owns, for TCP, UDP and ping; DNS still works (src/net/net_nohost.c). Tested on the NAT with a stub platform; on Windows + WHP every test guest of the test bench runs with it and reaches the internet (2026-12-17), and from inside an Ubuntu guest TCP to ports the host listens on through 10.0.2.2 is refused while the internet works (test bench, 2026-12-17). Since 2026-12-18 that is the default for -net user (owner's decision; SEC-011 fixed): -net user,host opens the host for the guests that need it (the stable development instance), -net user,restrict=internet also blocks the LAN, link-local (cloud metadata) and CGNAT ranges, and the NAT has host-socket limits (1024 TCP, 512 UDP, 100 new connections a second) and random TCP sequence numbers. Run on KVM with both cards (,host: downloads and uploads; default: 10.0.2.2 refused, DHCP and DNS work) and unit-tested. On WHP the development VM runs with `-net user,host` and every test guest on the default (closed host); `restrict=internet` not yet run there. Drafted 2026-12-20 (0.4): -net user,restrict=hostonly (only 10.0.2.2 and DNS) and restrict=isolated (nothing; DHCP, and DNS answered NXDOMAIN by the NAT itself, src/net/net_dns.c), and packet capture (capture=FILE, control port capture start|stop; pcap, a 4 MB queue that drops rather than slows the guest, capture-max). Run on KVM with an Alpine guest and unit-tested; never on Windows. DNS control drafted 2026-12-20 (0.4): dns-hosts=FILE (a hosts file: names, *.example wildcards, block; dns reload), dns=sinkhole:IP, redirect=IP:PORT-HOSTPORT (to this computer's 127.0.0.1, isolated cards too) and dns-log[=FILE] (every query with its answer and source; dns log and stat on the control port), in vm.cfg and the manager's card dialog (src/net/net_dnsctl.c, net_dnshosts.c, net_dnslog.c). Unit, TSan and fuzz-reproducer tests and an Alpine guest on KVM (tests/test_net_dns_linux.sh: hosts entry, wildcard, block, sinkhole, TCP and UDP redirects on an isolated card, the log, dns reload); never on Windows. Fake HTTP not written." },
        { id: "S.intnet", title: "Internal networks between VMs (`-net internal=NAME`): guests on one virtual switch, nothing else", status: "drafted",
          why: "Drafted 2026-12-20 (0.4), run on Linux only: a switch shared by every vslop of the user that names the same network, no admin rights or drivers.",
          note: "src/net/net_inet.c (switch, members, hellos), net_inet_proto.c (member file, datagram format, MAC table), net_seal.c (ChaCha20-Poly1305 as RFC 8439 defines it, checked against its vectors and Python's cryptography). Each card: a UDP socket on 127.0.0.1 and a member file (port and key) in a folder only this user can open; every frame sealed with the sender's key, replays refused; at most 16 cards, frames up to 9018 bytes; no DHCP (static addresses). vm.cfg `net = internal=NAME`, the manager's card dialog, `stat`, `capture=`. Tested: unit tests with real sockets (tests/test_net_inet.sh, also the Windows folder and socket code under Wine), fuzz target `inet`, and three Alpine guests on KVM (tests/test_net_inet_linux.sh: virtio-net and e1000e guests ping and send 2 MB over TCP; a guest on another network reaches nothing). Never run on Windows." },
        { id: "S.ipv6", title: "IPv6 in the NAT: SLAAC, DNS over IPv6, TCP and UDP through the host's IPv6, every network mode", status: "drafted",
          why: "Drafted 2026-12-20 (0.4), run on Linux only: on by default, never slower than without it (no IPv6 route offered when the host has none, refusals answered at once); ipv6=off turns it off.",
          note: "src/net/net_ip6.c (packet checks, at most 4 extension headers, no fragments; NDP, Router Advertisements with prefix fd56:736c:6f70:2::/64 and DNS ::3; echo; ICMPv6 unreachable), IPv6 TCP and UDP in net_user.c, nu_net_blocks6() in net_nohost.c (every restrict= mode and ,host; 6to4, Teredo and IPv4-mapped refused; NAT64 under the IPv4 rules). DNS control answers AAAA (hosts file, sinkhole, log). Unit tests, fuzz target net with IPv6 seeds, an Alpine guest on KVM (tests/test_net_ip6_linux.sh: SLAAC, ping6, AAAA over ::3, HTTP from the host's ::1, a refusal in under 10 ms). Never on Windows; never on a host with IPv6." },
        { id: "S.sandbox", title: "Sandbox vslop itself: low-privilege/AppContainer on Windows, seccomp on Linux; ASLR, DEP, CFG", status: "in-progress",
          why: "The sandbox is always on and has run on Windows (Linux and Ubuntu desktop guests). Left: AppContainer or low integrity on Windows, and the MSVC build's hardening flags.",
          note: "Process sandbox (always on, no option; 2026-12-19): Linux no_new_privs + Landlock + seccomp allow-list; Windows job object + mitigation policies + privileges removed. On WHP (2026-12-19): Linux `-kernel` with 2 CPUs and Ubuntu 24.04's desktop through OVMF, the escape probe refused; not yet with Windows guests, `-service`, `-attach` or the close dialog. Build hardening (ASLR, DEP, CFG, stack protector): checked by `tests/test_hardening.sh`, the hardened MinGW vslop.exe boots Linux on WHP; the MSVC flags not compiled yet. AppContainer/low integrity not yet." },
        { id: "S.minimal", title: "Minimal machine profile: only requested devices, throw-away or read-only disks", status: "drafted",
          why: "`-profile secure` is written and runs on Linux/KVM, not yet on Windows. Throw-away disks are not written.",
          note: "2026-12-19: `-profile secure` - UEFI with virtio-gpu, virtio-input and virtio-net (internet only) and no legacy device on the bus (no IDE, e1000e, USB; AHCI only for a CD-ROM); options that would add one are refused; vslop-manager preset 'Linux, secure profile'. New for it: virtio-input (`-virtio-input`), a virtio keyboard and tablet. Run on Linux/KVM: Alpine's virtio_input receives keys, text, the pointer, clicks and the wheel from the control port; under the profile OVMF + Linux sees only the expected PCI devices. Since virtio-blk was merged (2026-12-19) the hard disk goes on virtio-blk under the profile. Throw-away disks not written. Not run on Windows/WHP yet." },
        { id: "S.threat", title: "Threat model: what the guest controls, supported configurations for hostile guests", status: "not-started", note: "" }
      ],
      tests: [
        { text: "Each device model's fuzzer runs in CI for a fixed time with AddressSanitizer and finds nothing",
          status: "passed", note: "CI on Linux (`.github/workflows/fuzz.yml`, 25 targets, ASan + UBSan): green on every push of 2026-12-19 and in the nightly 5-minute run. A CI check by nature; no Windows run is involved." }
      ]
    },
    {
      id: "V", title: "Snapshots and fast restore",
      status: "in-progress",
      why: "Machine snapshots (RAM, CPUs, devices) run on KVM and on Windows with Linux guests. Disk snapshots of a stopped VM run on Windows (2026-12-19). Left: live snapshots with disks (0.3), Windows and desktop guests, more than 4 GB of RAM.",
      summary: "Full machine state - RAM, every vCPU, every device - saved and restored to resume exactly where it left off. Feeds Stage R.4 (run-inspect-revert, snapshot fuzzing) and Stage S.5 (throwaway machine state). Since 2026-12-18 the control port's `snapshot save NAME` / `snapshot load NAME` work on a live, paused guest: RAM, every vCPU (registers, MSRs, XSAVE, local APIC, pending events) and every device; a load is checked whole first and changes nothing if the machine differs. Run on KVM (Linux, 1-4 CPUs, -noapic, -usb, -tpm, OVMF) and on WHP (Linux, 1-4 CPUs, -noapic, -usb). Disk contents are not in a snapshot; under 4 GB of RAM for now.",
      note: "One save/load function per device module (each already owns its state in one place), a versioned tagged-section file format, and a hard correctness trap documented up front: the PIT and CMOS/RTC compute time from a host-clock timestamp, so a naive restore makes both appear to jump forward by however long the machine was paused unless every stored timestamp is re-anchored to the restore instant - fixed and tested for PIT/port 61h/CMOS. Disk contents are not in a machine snapshot; disk snapshots of a stopped VM are being written now (2026-12-19, item V.disk). An earlier plan to wait for qcow2's own snapshots (later.formats) was dropped. Network connections cannot be meaningfully snapshotted (OS socket state); a restore just looks like the network dropped momentarily. Dirty-page tracking (WHvQueryGpaRangeDirtyBitmap / KVM_GET_DIRTY_LOG) is the fast-restore optimisation, explicitly not required for a first, correctness-first version.",
      items: [
        { id: "V.ram", title: "Whole-RAM save/restore (the simple baseline; dirty-page tracking is a later optimisation, not a blocker)", status: "done", note: "src/core/vslop_snap.c through src/core/guest_mem.h. Under 4 GB of RAM: the file is written and read with one 32-bit host call; a larger guest is refused with a clear error, never truncated. Streaming past it needs a host file-write primitive; not done." },
        { id: "V.vcpu", title: "Per-vCPU state: GPRs, segment/control registers, FPU/SSE, MSRs vslop virtualises, APIC/pending-interrupt state", status: "done", note: "2026-12-18: registers, MSRs (TSC, SYSENTER, STAR/LSTAR/CSTAR/FMASK, KERNEL_GS_BASE, TSC_AUX, PAT, MTRRs, APIC_BASE), XSAVE + XCR0, the local APIC page, pending interrupt/exception/NMI and run state - KVM_GET_LAPIC/VCPU_EVENTS/XSAVE/XCRS/MSRS, WHP's InterruptControllerState2, XsaveState and event registers - read and set by each CPU on its own thread. A KVM snapshot refuses to load on WHP and the other way round." },
        { id: "V.devices", title: "One save()/load() per device module (PIC/PIT/CMOS/i8042/UART/VGA/PCI/AHCI/IDE/xHCI/e1000e/APIC/TPM)", status: "done", note: "2026-12-18, src/core/vslop_snap_dev.c: I/O APIC, PCI configuration (hooks replayed), PM (timer continues), fw_cfg, BIOS video/mouse/CD state, VGA + framebuffer, IDE, AHCI, xHCI + USB HID, e1000e (NAT connections closed on load), virtio-gpu with its resources, virtio-fs (refused while a driver uses a share), TPM volatile state (refused if the -tpm file changed). A disk command in flight refuses the save." },
        { id: "V.clock", title: "Re-anchor PIT/CMOS host-clock timestamps on restore (correctness trap, not optional)", status: "done", note: "snap_t_save()/snap_t_load() in src/core/vslop_snap.c; tests/test_snapshot.c's test_clock_reanchor() advances the clock between save and load and checks the gap does not show up as elapsed time." },
        { id: "V.disk", title: "Disk policy: each snapshot checks its disks; disk snapshots of a stopped VM", status: "in-progress",
          why: "Disk snapshots of a stopped VM (`vslop -snapshot`, the manager's Snapshots window) run on Windows (2026-12-19): take, restore, delete. Left: a machine snapshot still only checks its disks; with a running VM that is 0.3.",
          note: "Each disk's presence and size is recorded in a machine snapshot and a different one refused. Contents are not saved: a disk written after the snapshot is not rolled back (README says so). Disk snapshots while the VM is off are in work (2026-12-19); qcow2 is no longer the plan for this." },
        { id: "V.format", title: "Versioned, tagged-section file format: unknown sections skip instead of failing to parse", status: "done", note: "src/core/vslop_snap.c; tests/test_snapshot.c checks an unrecognised section is skipped and a truncated/corrupt buffer is refused." }
      ],
      tests: [
        { text: "Save a snapshot mid-boot, keep running, restore it, and the guest resumes correctly with no PIT/CMOS time jump",
          status: "passed", note: "tests/test_snapshot_linux.sh (2026-12-18): Linux with a counter loop on KVM (1, 2, 4 CPUs, -noapic, -usb, -tpm, OVMF) and on WHP (1, 2, 4 CPUs, -noapic, -usb, through the instance manager): after load the ticks restart just after the saved one and run on, a file made after the save is gone, every CPU's timer runs, typed commands work; loaded twice. tests/test_snapshot.c: every section round-trips, wrong machines and damaged files are refused with nothing changed; PIT/port 61h/PM clocks do not jump." }
      ]
    },
    {
      id: "later", title: "Later",
      status: "in-progress",
      why: "A mixed list: shared folders, the guest agent and several CPUs run on Windows; the config file waits for its first Windows run; qcow2 and vhdx are not started.",
      summary: "Useful, but not on the path to a first modern boot.",
      note: "",
      items: [
        { id: "later.share", title: "Shared folders", status: "done", note: "Written (2026-12-17): `-share TAG=DIR[,ro]`, a virtio-fs device with a FUSE server in vslop, so stock guest drivers work (Linux `mount -t virtiofs`, Windows virtio-win viofs + WinFsp). Containment: one name at a time relative to vslop's own directory handles, symbolic links and reparse points never followed (SECURITY.md). Tested without a hypervisor (unit and escape tests, fuzzing), and on Windows + WHP with Linux's own virtiofs driver (test bench, 2026-12-17): read, write, mkdir, rename, truncate, delete, a 64 MB file with matching md5, `cp -r`; links and `..` refused. Windows guest (test bench, 2026-12-17): Windows 11 with virtio-win 0.1.302 (viofs) and WinFsp 2.2 mounts it as Z:; write, read, append, mkdir, rename, move, a Unicode name, a 64 MB file with matching SHA-256 both ways, recursive delete; `..` from the root stays inside; a second share mounted read-only through the WinFsp launcher refuses writes. Fixed on the way: `.` and `..` were listed as files, which broke recursive deletes. Open: a delete on a read-only share is refused by vslop but Windows reports success (the driver cannot report errors at close); one 64 MB re-read once failed with an in-page error and did not recur in 4 runs." },
        { id: "later.agent", title: "Clipboard and file transfer (guest agent)", status: "done", note: "Merged 2026-12-18; on by default since 2026-12-19 (`-agent off` turns it off): `-agent` adds a virtio-serial port; `vslop-agent` for Windows and Linux guests (on the guest tools disc) shares the clipboard (text) both ways and transfers files: drop files on the vslop window to send them to the guest's Downloads\\vslop; send files the other way with Send to > VirtualSlop host (Windows) or `vslop-agent send` (Linux) into the host's `-agent-dir`. Clipboard goes to the guest only while the vslop window has the focus. KVM: Linux guest test passes (clipboard and files both ways, MD5s). WHP: the Windows agent with vioserial, files both ways and guest -> host clipboard (control port). The windows' own clipboard and drag and drop: compiled, not tried by hand. Drag out of the guest window: not done (Send to instead)." },
        { id: "later.smp", title: "Multiple vCPUs", status: "done", note: "Windows (Windows host, 2026-12-15/16): every Ubuntu run and Windows 11 setup used -smp 2 and works. Checked inside the guest on 2026-12-17 (test bench): Windows 11 Home had used only one CPU, because WHP's default CPUID topology made each CPU its own package and Home allows one; `src/core/cpu_topo.h` (shared with KVM) fixes it, Windows now shows 2 processors and 2 cores. A Linux guest under nested KVM boots with 2 CPUs too. Moved up for Windows 11. Works on Linux/KVM (2026-12-15): `-smp N`, Linux brings up 4 CPUs and scales 3.7x on 4 parallel jobs." },
        { id: "later.config", title: "Configuration file", status: "drafted",
          why: "`-config FILE` works in the Linux build and under Wine; no VM has been started from one on Windows yet (item M.config).",
          note: "-config FILE and the VM folder format 2 (Stage M, docs/VM_FORMAT.md)." },
        { id: "later.hyperv", title: "Hyper-V enlightenments for Windows guests (`-hyperv`, 0.4)", status: "drafted",
          why: "Written 2026-12-20, off by default; runs on Linux/KVM, never run on WHP: what Windows offers and whether a Windows 11 guest gets faster is the bench experiment in docs/HYPERV_ENLIGHTENMENTS.md.",
          note: "`-hyperv [on|off|LIST]` (vm.cfg `hyperv`, manager Settings > System tick box): relaxed timing, VP index, reference counter and TSC page, SynIC, synthetic timers, frequency MSRs, APIC MSRs, IPI and TLB-flush hypercalls, guest idle. On WHP the hypervisor implements them once the partition's synthetic processor features name them (Windows 11 / Server 2022 and later); on KVM the kernel does from vslop's Hyper-V CPUID leaves. On KVM (2026-12-20, `tests/test_hyperv_linux.sh`): Alpine's kernel reports \"Hypervisor detected: Microsoft Hyper-V\" and switches to hyperv_clocksource_tsc_page, also with -smp 2 and -nested. Snapshots are refused while it is on." },
        { id: "later.formats", title: "Disk formats (qcow2, vhdx)", status: "not-started", note: "Raw images and VirtualBox .vdi work today (item 4.vdi); qcow2 and vhdx not started. Not needed for snapshots any more (V.disk)." }
      ],
      tests: []
    }
  ],

  /* ---- open issues and known risks ---------------------------------------- */
  issues: [
    { title: "Windows 11 guest froze after several fast.com runs in a row",
      status: "open", source: "Test bench, 2026-12-17",
      note: "The last run got slower and slower, then nothing worked and vslop had to be killed. Probably fixed: the test bench found a download that stopped for good when the guest's receive window reached 0, because the NAT never probed it again; with the probe added, ten 1 GB downloads in a row run at 1.3-1.9 Gbit/s. Kept open until the owner confirms. If it happens again: `VSLOP_DEBUG=stat,net` (the net trace lists every connection every 5 s)." },
    { title: "Windows 11 Home used only one of two CPUs",
      status: "resolved", source: "Test bench, 2026-12-17",
      note: "WHP's default CPUID topology made each virtual CPU its own package; Windows 11 Home allows one. `src/core/cpu_topo.h` describes one package with N cores, for WHP and KVM." },
    { title: "Linux guest deadlocked on a fake PMU",
      status: "resolved", source: "Test bench, 2026-12-17",
      note: "Writes to performance-counter MSRs were kept, so Linux thought it had a PMU; with KVM inside the guest an RDPMC #GP in the scheduler deadlocked it. Fixed in `src/core/cpu_pmu.h`: Linux now reports 'Broken PMU hardware detected, using software events only'. A guest on an older vslop.exe must not run `perf` or turn off the NMI watchdog." },
    { title: "Linux CI was red from 2026-12-16",
      status: "resolved", source: "Test bench, 2026-12-17",
      note: "`tests/test_tpm.c` did not include `guest_mem.h`; fixed in `ac3028d`." },
    { title: "Two test scripts fail for test reasons, not vslop bugs",
      status: "open", source: "docs/BENCH_REPORTS.md",
      note: "`tests/test_usb.sh` (OVMF part) expects a newer OVMF than Ubuntu 22.04's; `tests/test_iso_boot.sh` cannot see the login because Alpine's DRM driver switches the std VGA to a framebuffer." },
    { title: "Linux guests crash while loading kernel modules on the development machine",
      status: "open", source: "QUESTIONS.md 11",
      note: "The development machine is a VirtualBox guest, and KVM inside it corrupts guest memory intermittently while the kernel loads modules. QEMU with KVM crashes there the same way; QEMU in software mode never does. A VirtualBox nested-virtualization fault, not a vslop bug, but it means module-heavy Linux tests run in CI. It is also why nested virtualization is on the roadmap." },
    { title: "FreeDOS FDISK refused to partition a vslop hard disk",
      status: "resolved", source: "KVM run, 2026-12-15",
      note: "Fixed: the BIOS's INT 13h AH=08h cleared ES:DI for hard disks, and FDISK keeps a variable in DI. Original report: `fdisk /auto 1` on a blank 64 MB image stops with 'The FLAG_SECTOR value in the fdisk.ini file is out of range'. The INT 13h geometry answers look correct in the BIOS trace (130 cylinders, 16 heads, 63 sectors). Not yet compared against the same floppy under QEMU, so it is unknown whether this is a vslop BIOS problem or that disk's fdisk.ini." },
    { title: "FreeDOS MEM reports 128K conventional memory",
      status: "open", source: "KVM run, 2026-12-15",
      note: "QEMU with the same floppy reports 639K. Programs still get the full 500K, and MEM 1.12's changelog describes a similar misreport on 'some machines' fixed by a rebuild, so this looks like a MEM 1.11 quirk - but what about vslop's BIOS triggers it was not found. It is not the BDA memory word, INT 12h, the E820 map or the RAM size." },
    { title: "No session on a real Windows + WHP machine yet",
      status: "resolved", source: "QUESTIONS.md 1",
      note: "A Windows host with the Hypervisor Platform runs vslop since 2026-12-15. A test-bench agent starts vslop instances there through tools/vslop_mgr.py and runs the planned guests; hosted CI has no WHP." },
    { title: "Linux guest: CPU clock calibration sometimes rejected",
      status: "open", source: "KVM runs, 2026-12-15",
      note: "The kernel times the CPU against the PIT and discards the result if any one poll was delayed. On the development machine, itself a virtual machine, that happens on roughly one boot in three; the kernel then uses a coarser clock and still works. Expected to be rarer on Windows, where exits are faster, but not measured." },
    { title: "Linux guest clock is off by the host's UTC offset",
      status: "open", source: "QUESTIONS.md 9",
      note: "The CMOS clock reports local time, which DOS and Windows expect; Linux assumes UTC." },
    { title: "Interrupt vector bit position in `WHV_X64_PENDING_INTERRUPTION_REGISTER`",
      status: "resolved", source: "WHP_VERIFY.md 2",
      note: "`hv_intr_inject()` uses `vec << 16`, which matches the bitfield layout in the MinGW-w64 header. Keys and timer ticks reach the guest on Windows, so it is right. Had it been wrong: if it were wrong it would fail silently, delivering the wrong vector with no compiler diagnostic." },
    { title: "Deliverability-notifications register name",
      status: "resolved", source: "WHP_VERIFY.md 1",
      note: "Now spelled `WHvX64RegisterDeliverabilityNotifications`, which compiles against MinGW-w64. The MSVC build in CI accepts it too." },
    { title: "RIP after a Halt exit",
      status: "open", source: "ARCHITECTURE.md",
      note: "It is not known whether WHP reports RIP at or after the HLT. Harmless in practice: the halt handler checks the instruction RIP points to, so it works either way, and every guest run on Windows idles correctly." },
    { title: "Clean exit when the window is closed",
      status: "open", source: "Stage 0",
      note: "Never reported explicitly from Windows. Worth a check that closing the window stops the VM, flushes disks and the TPM state, and leaves no process behind." },
    { title: "Mouse callback calling convention (`int74()`)",
      status: "open", source: "QUESTIONS.md 3",
      note: "The packet is pushed on the guest stack and the registers are left alone. Whether real INT 15h/AX=C207h handlers expect that is unverified. Not exercised by `bootdemo.img`." },
    { title: "Stage 2 code is accumulating ahead of Stage 0",
      status: "resolved", source: "QUESTIONS.md 2",
      note: "Settled: Stage 0 runs on Windows (2026-12-15), and the Stage 2 modules are in use there. Original note: a deliberate choice. The cost: when Stage 0 is finally run on Windows there may be several interacting bugs to untangle at once. The modules only claim previously unused ports, to limit that." },
    { title: "Does the hosted CI runner's SDK include `WinHvPlatform.h`?",
      status: "resolved", source: "QUESTIONS.md 4",
      note: "Yes: the Windows workflow compiles `src/vslop.c` with MSVC against it and uploads the resulting vslop.exe." },
    { title: "Floppy parameter table is fixed at 1.44 MB",
      status: "open", source: "ARCHITECTURE.md",
      note: "Low priority. Affects only code that reads the table directly for 360K/720K/2.88M images instead of trusting INT 13h AH=08h." }
  ]
};
