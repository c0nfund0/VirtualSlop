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
 *    "not-started"
 *    "blocked"
 *
 *  House rule (AGENTS.md rule 1): never set "done" or "passed" for something
 *  that has not actually been run. "drafted" is the honest word for code that
 *  exists but has only been read, syntax-checked or modelled.
 */
window.VSLOP_STATUS = {

  lastUpdated: "2026-12-15",

  /* ---- status vocabulary: label shown on the badge, tone = colour family -- */
  statuses: {
    "done":        { label: "Done",              tone: "ok",    meaning: "Run on real Windows + WHP and passed its acceptance test." },
    "in-progress": { label: "In progress",       tone: "info",  meaning: "Being worked on; partly written." },
    "drafted":     { label: "Drafted, untested", tone: "warn",  meaning: "Code exists but this part has not been seen working on Windows + WHP. May have been modelled or checked off-target; see the note." },
    "not-started": { label: "Not started",       tone: "mute",  meaning: "No code yet." },
    "blocked":     { label: "Blocked",           tone: "block", meaning: "Cannot start until an earlier item is finished." },
    "passed":      { label: "Passed",            tone: "ok",    meaning: "This check was actually run, where the row says, and passed." },
    "failed":      { label: "Failed",            tone: "bad",   meaning: "This check was actually run and failed." },
    "not-run":     { label: "Not run",           tone: "mute",  meaning: "Never run." },
    "unknown":     { label: "Unknown",           tone: "mute",  meaning: "No result is recorded." },
    "open":        { label: "Open",              tone: "warn",  meaning: "Unresolved question or risk." },
    "resolved":    { label: "Resolved",          tone: "ok",    meaning: "Settled." }
  },

  /* ---- the one-paragraph truth, shown at the top of the Overview page ---- */
  headline: {
    status: "in-progress",
    title: "vslop boots FreeDOS on Windows, and Linux on its KVM build.",
    detail: "On Windows with the Hypervisor Platform enabled, the project owner has booted the test image and FreeDOS and run the benchmark (manual sessions, 2026-12-15). The machine itself - built-in BIOS, devices, boot logic - is shared with a Linux/KVM build, where a stock Linux kernel now also boots to a shell on a serial console. That Linux path has not been run on Windows yet. Still missing: a disk or network for Linux guests, booting DOS from hard disk or ISO, and everything a Windows guest needs.",
    currentStage: "L",
    nextStep: "Run the direct Linux boot (`vslop -kernel`) on Windows: it works on Linux/KVM and its Windows side has never run. Then a disk for Linux guests, and FreeDOS from hard disk and ISO."
  },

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
      note: "Reported by the project owner after enabling the Windows Hypervisor Platform feature. Before that, the program stopped at its own startup check with 'Windows Hypervisor Platform is not available', as designed. Hosted CI runners cannot do this, so it stays a manual check."
    },
    {
      id: "win-stage0", target: true,
      what: "Stage 0 acceptance test: `vslop -fda tests/bootdemo.img`",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-15",
      note: "Owner-reported, using the MinGW cross-build: the boot demo came up and worked the same way as under Linux, and F11 (reset) and F12 (release mouse) work. Closing the window cleanly was not reported on."
    },
    {
      id: "win-freedos", target: true,
      what: "FreeDOS boots under `vslop.exe`",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-15",
      note: "Owner-reported: the FreeDOS 1.4 floppy edition (`144m/x86BOOT.img`) boots; language chosen from the menu, 'No' at the install question, down to the prompt. Commands run at the prompt were not reported."
    },
    {
      id: "win-fastpath", target: true,
      what: "BIOS fast path on Windows (`src/bios_fast.S`)",
      where: "Windows + WHP",
      status: "passed", date: "2026-12-15",
      note: "Owner-reported, with console output: the benchmark's BIOS key-poll rate rose from 310 thousand to 10.2 million calls per second, the other seven tests stayed within 3%, and the boot demo and FreeDOS still boot and take typing normally."
    },
    {
      id: "win-bench", target: true,
      what: "Benchmark image under vslop and under VirtualBox",
      where: "Windows + WHP, same machine",
      status: "passed", date: "2026-12-15",
      note: "Owner-run, screenshots in `bench/results/`. With the Windows hypervisor on, VirtualBox interpreted guest code about 200 times slower than vslop ran it until the guest enabled the A20 line, and matched vslop on raw CPU speed after that. Single runs; see `bench/README.md`."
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
      note: "`vslop -fda tests/bootdemo.img -keys 'ABC\\e' -expect 'vslop test OK'`: banner printed, keys echoed, exit status 0. This runs the same `src/vslop_core.h` the Windows build uses (BIOS, boot logic, interrupt queue), on real hardware virtualization. It does not run the WHP run loop, the window or the input code in `src/vslop.c`."
    },
    {
      id: "lin-linux", target: false,
      what: "Linux kernel to a shell under `vslop -kernel`",
      where: "Linux + KVM",
      status: "passed", date: "2026-12-15",
      note: "`tests/test_linux_boot.sh`: Alpine Linux's 6.6 \"virt\" kernel, loaded directly with a BusyBox initramfs, boots to a shell on the serial console, runs a typed command, shows timer and serial interrupts arriving through the PIC, and powers off. No BIOS, disk, network or display is involved. The kernel's CPU-clock calibration against the PIT is rejected on some runs on the development machine, which is itself a virtual machine; the kernel then uses a coarser clock."
    },
    {
      id: "win-linux", target: true,
      what: "Linux kernel to a shell under `vslop.exe -kernel`",
      where: "Windows + WHP",
      status: "not-run", date: "",
      note: "The Windows side of the same feature (protected-mode entry, CPUID filtering, HLT handling, console input) is written and compiles. Never run."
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
      status: "in-progress",
      summary: "Compile `src/vslop.c` on Windows, fix the API name and type errors, and get the boot demo on screen.",
      note: "The boot demo runs on Windows and F11 reset works (owner-reported, 2026-12-15). Only a clean exit on closing the window is unconfirmed.",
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
          status: "drafted",
          note: "The BIOS wait loop's workaround works on Windows (keyboard waits behave). Which of the two WHP does is still not known, and the separate workaround for a Linux guest's idle loop has not run." }
      ],
      tests: [
        { text: "`vslop -fda tests/bootdemo.img` shows \"vslop test OK\", echoes typed keys, ESC halts",
          status: "passed",
          note: "Owner-reported on Windows + WHP, 2026-12-15: worked the same way as under Linux/KVM." },
        { text: "F11 resets; closing the window exits cleanly",
          status: "in-progress", note: "F11 reset works (owner-reported, 2026-12-15). Closing the window not reported." }
      ]
    },
    {
      id: "1", title: "Real-mode DOS with BIOS services only",
      status: "drafted",
      summary: "Boot FreeDOS from a floppy image, then a hard disk image, then a bootable ISO, using nothing but the built-in BIOS interrupt services.",
      note: "The BIOS services this needs are written (INT 10h, 13h, 15h, 16h, 1Ah, El Torito boot, mode 13h, PS/2 mouse via INT 15h/C2) and live in the shared core, so they can be tried under Linux/KVM first. FreeDOS boots under Linux/KVM (1.3 floppy, to a working prompt) and, owner-reported, on Windows (2026-12-15). Hard disk and ISO boot have not been demonstrated anywhere. Known gaps to check on first run: the INT 16h wait loop and HLT/RIP behaviour, timer tick rate, mouse capture feel.",
      items: [
        { id: "1.floppy", title: "Boot from a floppy image", status: "in-progress",
          note: "FreeDOS boots under Linux/KVM and, owner-reported, on Windows. Geometry is guessed from file size. The floppy parameter table is fixed at 1.44 MB regardless of the image." },
        { id: "1.hdd", title: "Boot from a raw hard disk image", status: "drafted",
          note: "Under KVM, FreeDOS sees the disk (INT 13h 08h/41h/48h/42h answered) but FDISK refused to partition it, so no disk boot yet - see open issues. INT 13h CHS plus LBA extensions (41h-48h). Synthetic geometry: 16 heads, 63 sectors, at most 1024 cylinders." },
        { id: "1.cd", title: "Boot from an ISO (El Torito)", status: "drafted",
          note: "No-emulation and floppy-emulation boot are written. Hard-disk-emulation boot is not supported." },
        { id: "1.video", title: "80x25 text mode and VGA mode 13h in the window", status: "drafted",
          note: "Other graphics modes are ignored." },
        { id: "1.kbd", title: "Keyboard through the BIOS buffer (INT 16h)", status: "drafted", note: "" },
        { id: "1.mouse", title: "PS/2 mouse through INT 15h/C2", status: "drafted",
          note: "The callback calling convention in `int74()` is unverified (see open issues)." }
      ],
      tests: [
        { text: "FreeDOS boots to a prompt; `dir`, a text editor, keyboard repeat and Ctrl combinations work",
          status: "not-run", note: "" },
        { text: "Mouse works with a PS/2 DOS driver (CTMOUSE `/P`); a mode 13h demo program runs",
          status: "not-run", note: "" }
      ]
    },
    {
      id: "2", title: "Legacy device modules",
      status: "in-progress",
      summary: "Emulate the classic PC chipset as optional modules that register I/O port ranges with `bus_add_port()`.",
      note: "Started early, on purpose. The interrupt controller, timer, clock and serial port now work for a directly booted Linux kernel on Linux/KVM (see Stage L); on Windows only serial output has been seen working. The keyboard controller delivers no real keys, and there is no disk controller or VGA register set yet.",
      items: [
        { id: "2.pic", title: "PIC (8259) + PIT (8254) + port 61h", status: "drafted",
          note: "Delivers real interrupts for a directly booted Linux kernel (seen working on Linux/KVM, 2026-12-15: timer on IRQ0, serial on IRQ4, the kernel times the CPU against counter 2). Guests on the built-in BIOS still get interrupts from the older fixed-vector path, not from the PIC. Not yet run on Windows. Logic also checked against a Python model (`tests/test_pic_pit.py`)." },
        { id: "2.i8042", title: "i8042 keyboard/mouse controller (ports 60h/64h)", status: "drafted",
          note: "Linux probes it without complaint and its reset pulse resets the machine. Controller protocol only (self-test, command byte, output port). Does not deliver real keystrokes - a guest reading scan codes from port 60h gets ACKs, never key data. The reset-line bit is wired to the existing reset flag. Model: `tests/test_i8042.py`." },
        { id: "2.cmos", title: "CMOS/RTC (ports 70h/71h)", status: "drafted",
          note: "A Linux guest sets its clock from it (Linux/KVM), two hours off because it reports local time where Linux expects UTC. 128-byte NVRAM; date and time read live from the host clock; BCD/binary and 12h/24h honoured; memory-size bytes mirror the BIOS data area. Model: `tests/test_cmos.py`." },
        { id: "2.vga", title: "VGA register set (CRTC cursor, 3DAh retrace, DAC ports)", status: "not-started",
          note: "Today the display is driven only through INT 10h and direct writes to video memory." },
        { id: "2.ata", title: "ATA/ATAPI primary channel (PIO) for hard disk and CD", status: "not-started",
          note: "The largest remaining piece of this stage. Needs string I/O, and probably instruction emulation for 32-bit guests with paging." },
        { id: "2.uart", title: "16550 UART, COM1 (ports 3F8h-3FFh)", status: "drafted",
          note: "Works both ways on Linux/KVM (2026-12-15): it is the console of a directly booted Linux kernel, with receive and transmit interrupts. Transmit also seen working on Windows (benchmark output). Receive and interrupts not yet run on Windows. Model: `tests/test_uart.py`." }
      ],
      tests: [
        { text: "Programs that read the timer directly get correct values", status: "not-run", note: "" }
      ]
    },
    {
      id: "L", title: "Linux by direct kernel boot",
      status: "in-progress",
      summary: "The shortest route to a real protected-mode operating system: load a Linux kernel directly (`-kernel`), with no BIOS, boot loader or disk, and give it a serial console.",
      note: "Taken ahead of Stage 3 on purpose. It passes on Linux/KVM; the Windows side is written and compiles but has never run. The guest sees a deliberately tiny machine - one CPU, PIC, PIT, CMOS clock, one serial port - so its root filesystem has to be an initrd.",
      items: [
        { id: "L.loader", title: "Kernel loader: image, initrd, command line, memory map (Linux 32-bit boot protocol)", status: "drafted",
          note: "Works on Linux/KVM with Alpine's 6.6 kernel. On Windows, starting the CPU in protected mode has not run." },
        { id: "L.irq", title: "PIC and PIT deliver real interrupts", status: "drafted",
          note: "Works on Linux/KVM: the kernel runs tickless on PIT interrupts and can time the CPU against the PIT. Not run on Windows." },
        { id: "L.serial", title: "Serial console in both directions; the host terminal is the console", status: "drafted",
          note: "Works on Linux/KVM, interactively and scripted. Console input on Windows has not run." },
        { id: "L.cpuid", title: "Hide hardware the machine lacks (local APIC, the host hypervisor's guest interface)", status: "drafted",
          note: "Works on Linux/KVM. The Windows version uses CPUID exits and has not run." }
      ],
      tests: [
        { text: "A distribution kernel boots to a shell on the serial console, accepts typed commands, powers off", status: "in-progress",
          note: "Passes on Linux/KVM (`tests/test_linux_boot.sh`). Not run on Windows." }
      ]
    },
    {
      id: "3", title: "Platform for protected-mode operating systems",
      status: "not-started",
      summary: "Everything a 32-bit or 64-bit kernel expects once it stops calling the BIOS: memory-mapped I/O, the APIC interrupt architecture, and real firmware.",
      note: "",
      items: [
        { id: "3.mmio", title: "MMIO dispatch with WinHvEmulation; `bus_add_mmio`", status: "not-started",
          note: "Today any access outside RAM stops the VM with a message." },
        { id: "3.lapic", title: "Local APIC (WHP `LocalApicEmulationMode`)", status: "not-started", note: "" },
        { id: "3.ioapic", title: "I/O APIC", status: "not-started", note: "" },
        { id: "3.seabios", title: "Replace the built-in BIOS with SeaBIOS", status: "not-started",
          note: "Needs fw_cfg or enough chipset, a PCI host bridge, CMOS, PIC and PIT." }
      ],
      tests: [
        { text: "Boot a Linux live ISO to a text console", status: "not-run", note: "" },
        { text: "Boot a Windows 7/XP-era installer (if attempted)", status: "not-run", note: "" }
      ]
    },
    {
      id: "4", title: "Modern guests",
      status: "not-started",
      summary: "UEFI firmware, ACPI, a PCI bus and paravirtual devices - the platform current Linux and Windows installers assume.",
      note: "",
      items: [
        { id: "4.ovmf", title: "UEFI via an OVMF firmware image", status: "not-started", note: "" },
        { id: "4.acpi", title: "ACPI tables", status: "not-started", note: "" },
        { id: "4.pci", title: "PCI bus with configuration space", status: "not-started", note: "" },
        { id: "4.blk", title: "virtio-blk", status: "not-started", note: "" },
        { id: "4.net", title: "virtio-net (or e1000)", status: "not-started", note: "" },
        { id: "4.gpu", title: "Framebuffer GPU (bochs/std-VGA or virtio-gpu)", status: "not-started", note: "" },
        { id: "4.secureboot", title: "OVMF built with `SECURE_BOOT_ENABLE=TRUE` and the default Microsoft KEK/db variable store", status: "not-started",
          note: "So that Secure-Boot-capable firmware is there from the start instead of retrofitted for Stage 4b." }
      ],
      tests: [
        { text: "Linux installer completes onto a disk", status: "not-run", note: "" },
        { text: "Windows 10 installer runs", status: "not-run", note: "" }
      ]
    },
    {
      id: "4b", title: "Windows 11 (TPM 2.0 + Secure Boot)",
      status: "blocked",
      summary: "Windows 11 setup additionally requires a TPM 2.0 device and Secure Boot. A confirmed goal, and real new work rather than a flag to flip.",
      note: "Blocked on Stage 3 (MMIO dispatch) and Stage 4 (ACPI). WHP does not expose Hyper-V's own virtual TPM, so vslop needs its own software TPM.",
      items: [
        { id: "4b.prereq", title: "Prerequisite: Stage 3 MMIO dispatch and Stage 4 ACPI tables working", status: "blocked",
          note: "A TPM 2.0 device is MMIO-only and is discovered through ACPI." },
        { id: "4b.tpmlib", title: "Embed an existing TPM 2.0 implementation (most likely `ms-tpm-20-ref`)", status: "not-started",
          note: "Writing a TPM 2.0 command processor from scratch is explicitly ruled out." },
        { id: "4b.crb", title: "CRB (Command Response Buffer) MMIO register emulation", status: "not-started", note: "" },
        { id: "4b.acpi", title: "ACPI `TPM2` table and a DSDT device with `_HID MSFT0101`", status: "not-started", note: "" }
      ],
      tests: [
        { text: "Windows 11 installer's hardware check passes and setup proceeds past the TPM / Secure Boot gate",
          status: "not-run", note: "" }
      ]
    },
    {
      id: "later", title: "Later",
      status: "not-started",
      summary: "Useful, but not on the path to a first modern boot.",
      note: "",
      items: [
        { id: "later.snap", title: "Snapshots", status: "not-started", note: "" },
        { id: "later.share", title: "Shared folders", status: "not-started", note: "" },
        { id: "later.smp", title: "Multiple vCPUs", status: "not-started", note: "The partition is created with one virtual processor." },
        { id: "later.config", title: "Configuration file", status: "not-started", note: "" },
        { id: "later.formats", title: "Disk formats (qcow2, vhdx)", status: "not-started", note: "Only raw images today." }
      ],
      tests: []
    }
  ],

  /* ---- open issues and known risks ---------------------------------------- */
  issues: [
    { title: "FreeDOS FDISK refuses to partition a vslop hard disk",
      status: "open", source: "KVM run, 2026-12-15",
      note: "`fdisk /auto 1` on a blank 64 MB image stops with 'The FLAG_SECTOR value in the fdisk.ini file is out of range'. The INT 13h geometry answers look correct in the BIOS trace (130 cylinders, 16 heads, 63 sectors). Not yet compared against the same floppy under QEMU, so it is unknown whether this is a vslop BIOS problem or that disk's fdisk.ini." },
    { title: "FreeDOS MEM reports 128K conventional memory",
      status: "open", source: "KVM run, 2026-12-15",
      note: "QEMU with the same floppy reports 639K. Programs still get the full 500K, and MEM 1.12's changelog describes a similar misreport on 'some machines' fixed by a rebuild, so this looks like a MEM 1.11 quirk - but what about vslop's BIOS triggers it was not found. It is not the BDA memory word, INT 12h, the E820 map or the RAM size." },
    { title: "No session on a real Windows + WHP machine yet",
      status: "resolved", source: "QUESTIONS.md 1",
      note: "The owner has a Windows machine with the Hypervisor Platform enabled and ran vslop on it on 2026-12-15. Testing there is manual: results reach the project as reports, not as CI." },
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
      note: "It is not known whether WHP reports RIP at or after the HLT. The Halt case has a workaround that covers the BIOS wait loop only." },
    { title: "Mouse callback calling convention (`int74()`)",
      status: "open", source: "QUESTIONS.md 3",
      note: "The packet is pushed on the guest stack and the registers are left alone. Whether real INT 15h/AX=C207h handlers expect that is unverified. Not exercised by `bootdemo.img`." },
    { title: "Stage 2 code is accumulating ahead of Stage 0",
      status: "open", source: "QUESTIONS.md 2",
      note: "A deliberate choice. The cost: when Stage 0 is finally run on Windows there may be several interacting bugs to untangle at once. The modules only claim previously unused ports, to limit that." },
    { title: "Does the hosted CI runner's SDK include `WinHvPlatform.h`?",
      status: "open", source: "QUESTIONS.md 4",
      note: "Expected, not confirmed here. If the Windows build fails on a missing header rather than a code error, that is the answer." },
    { title: "Floppy parameter table is fixed at 1.44 MB",
      status: "open", source: "ARCHITECTURE.md",
      note: "Low priority. Affects only code that reads the table directly for 360K/720K/2.88M images instead of trusting INT 13h AH=08h." }
  ]
};
