# AGENTS.md - read this first

Working notes for whoever continues this project, human or agent. README.md is
the user-facing introduction; this file is the state of the work and the rules.

## Goal
VirtualSlop is a small PC virtual machine for modern Windows, built on the
Windows Hypervisor Platform (WHP). The program is `vslop`. Start with a
bare-minimum core; everything else is an optional module added later. Ultimate
goal: boot modern Windows and Linux guests.

Why (confirmed by the owner, 2026-12-15): a replacement for VirtualBox on
Windows. VirtualBox runs poorly once the Windows hypervisor is active, and
that is hard to keep off (WSL2, Docker Desktop, Windows security features).
vslop works with the Windows hypervisor rather than against it, so requiring
the "Windows Hypervisor Platform" feature is by design, not a limitation to
engineer around.

Naming: until 2026-12-15 the program and its sources were called `vmmin`;
older commits, CI runs and the owner's earlier Windows test reports use that
name. Same thing.

License: GPL-2.0-or-later (owner's choice, 2026-12-15: GPL, compatible
with QEMU, most of which is GPL-2.0-only; "or later" keeps GPLv3 code
usable too). Every source file
starts with an `SPDX-License-Identifier: GPL-2.0-or-later` line; give new
files one too. Do not copy in code under an incompatible license.

## Working rules
1. Do the work on a real Windows machine: build, run, fix. Do not claim
   something works until it has been run.
2. Keep the core minimal. New hardware goes in a module that registers with
   `bus_add_port()` (see the debug console example). Do not grow the core.
3. Fix one thing at a time; re-run the boot image test after each change.
4. **Account safety:** do not use the user's Claude/Anthropic account details
   for any online activity (git commits, pushes, issues, etc.). Always ask the
   user which identity or remote to use first. Do not push anywhere without
   being told where.
5. Report honestly: what compiled, what ran, what is still untested.
6. All build output goes to `build/`. Never write build products anywhere
   else, and keep the repository root free of source files.
7. Write code to `docs/CODING.md` (where the code should go; older code
   is refactored toward it step by step, not imitated).
8. Two agents work on this repository (2026-12-17): a feature agent that
   pushes to `bootstrap` or `feature/*` branches from another machine, and
   a test-bench agent that tests each push on WHP and records the results in
   `docs/BENCH_REPORTS.md`. The feature agent must read `docs/AGENT_HANDOFF.md` before its
   first commit, and `docs/BENCH_REPORTS.md` after every pull.
9. Scoped tests while working, the full suite at push time (owner,
   2026-12-19): agents (and subagents on feature branches) run `make
   test-changed` while developing and before handing work back; the full
   `make test` runs only before a push to `bootstrap` (by the agent doing
   the merge/push) and in CI on every push.

## How development and testing work
- The machine (device bus, device modules, built-in BIOS, boot logic,
  Linux loader) is one module per `.c`/`.h` pair under `src/core/`,
  `src/bios/`, `src/dev/`, `src/net/`, `src/disk/` and `src/ctl/`
  (docs/CODING.md 1.3a, since 2026-12-18; before that it was one header,
  `src/vslop_core.h`, pulled into one translation unit). It makes no host
  or hypervisor calls. Both programs link the same modules with one
  platform layer: `src/vslop.c` + `src/host/host_win.c`,
  `host_fs_win.c` (Windows: WHP, window, console) or `src/vslop_kvm.c` +
  `src/host/host_posix.c`, `host_fs_posix.c` (Linux: KVM, terminal). What
  runs under KVM is therefore the same machine code Windows runs; only the
  platform layer differs, and that part of `vslop.c` can be tested on
  Windows only.
- **The Linux development machine is a VirtualBox guest on the owner's
  Windows machine**, which is also the only WHP test bed. It has `/dev/kvm`
  only while the Windows hypervisor is switched off (`bcdedit /set
  hypervisorlaunchtype off` + reboot; `auto` to turn it back on). Agreed way
  of working (owner, 2026-12-15): develop and test on KVM with the hypervisor
  off, then the owner switches it on and runs the Windows build at each
  milestone. Check `ls /dev/kvm` at the start of a session. Without it,
  Linux-side checks are compiling, `tools/vslop_emu.py`, the model tests and
  QEMU `-accel tcg`.
- Tests while developing: `make test-changed` (`tools/test_changed.py`)
  runs `make` (the MinGW builds too, when installed) and then only the
  tests that cover the files changed since the merge-base with
  `origin/bootstrap`, uncommitted and untracked files included.
  `BASE=REF` compares with another ref, `DRY=1` only lists the choice and
  why, `EXTRA=1` also runs covering tests kept out of `make test`
  (test_net.sh, test_iso_boot.sh, test_virtiofs_linux.sh). Coverage is
  read from the test scripts themselves (the files they build and name,
  `# covers:` lines; fuzz targets from their harness and the
  `# fuzz-covers` lines in tests/test_fuzz_repro.sh); a change to
  src/core/base, guest_mem, bus, machine, vslop_core.h, src/plat.h, the
  Makefile or tests/srcs.sh runs the whole suite, and a src/ file no
  test names runs a smoke set; docs alone run nothing. Rules and
  examples: docs/CODING.md 7.4. `tests/test_select.sh` tests the choice.
- There is no automated way to run on WHP. Ask the owner, batch what needs
  testing into one request, and give exact commands and the files from
  `build/` to copy.
- CI (docs/CI_RUNNER.md has the table): every push runs all of `make
  test` on an Ubuntu 24.04 runner with KVM (real guests, the Windows
  builds under Wine), the guest tests kept out of `make test`, vslop built
  with ASan/UBSan booting guests, the Windows test programs natively on
  Windows, MSVC and MinGW builds, and a short libFuzzer run per target
  (5 min nightly). Hosted runners have no WHP: nothing there runs
  `vslop.c`'s hypervisor code. `whp-bench.yml` is ready for a self-hosted
  runner on the owner's machine (off until set up; never for pull
  requests). The Windows workflow uploads `vslop-windows` (`vslop.exe` +
  `bootdemo.img`), a fresh MSVC build without Visual Studio.

## Current state (2026-12-17)
Run on Linux/KVM:
- `tests/bootdemo.img` passes (`make test`).
- FreeDOS 1.3 boot floppy boots to a working `A:\>` (`ver`, `dir`, `mem`).
  Not re-run since the interrupt and serial changes for Linux boot.
- **Linux boots**: `-kernel` starts Alpine's 6.6 "virt" kernel directly, to a
  BusyBox shell on the serial console, with timer and serial interrupts
  through the PIC; `tests/test_linux_boot.sh` repeats it. The kernel's
  CPU-clock calibration against the PIT is rejected on some runs here
  (timing noise; this machine is itself a VM); it then uses a coarser clock.
- **Snapshots (Stage V), 2026-12-18: save and load on a live guest.**
  Control port `snapshot save NAME` / `snapshot load NAME` (paused
  machine; NAME a bare file name in `-snapdir DIR` or the working folder;
  save never replaces a file; `snap_exists()` now uses
  `host_path_exists()`, so a file another process holds open counts).
  Holds RAM, every vCPU (`struct CpuState`: registers, MSRs, XSAVE + XCR0,
  local APIC page, pending events and run state; each CPU reads/sets its
  own on its own thread via `ctl_snap_req[]` in control.h) and every
  device (`src/core/vslop_snap.c` Stage 2 modules, `src/core/vslop_snap_dev.c` the
  rest). `SNAP_VERSION` 4. Load = two passes: check everything (format,
  -m, -smp, devices, disk sizes, -tpm file hash, KVM vs WHP) and change
  nothing if refused, then apply. Refused at save: disk command in
  flight; a `-share` in use by its guest driver. Not held: disk contents
  (not rolled back - load only onto unchanged disks), NAT connections
  (closed on load). Under 4 GB RAM. Run: KVM (`tests/test_snapshot_linux.sh`:
  Linux 1/2/4 CPUs, -noapic, -usb, -tpm, OVMF) and WHP via the manager
  (same driver, Linux: -smp 2 -usb, -smp 4, -smp 1 -noapic, 2026-12-18;
  no MSR/APIC/XSAVE refusals
  logged). **Never run with Windows or a desktop guest** (8 GB guests
  exceed the limit; the bench's D: had 3 GB free).
- **GDB on WHP with 2+ CPUs, two more crash bugs found and fixed
  (2026-12-17), neither verified on real WHP:**
  1. Bench report 18:51 (re-opened after `whp_clear_halt()`, which fixed
     a real but different problem): `gdb_plat_debug()` recomputed and
     applied the partition-wide exception-exit bitmap from each CPU's own
     thread, independently, right before that CPU's own next entry - the
     bench's instrumented trace caught two CPUs doing this concurrently,
     and WHP left the one that lost the race unable to run
     (`WHV_E_INVALID_VP_STATE`); confirmed by the bench's own experiment
     (set once at setup, never touched again at runtime: 8 sessions, 16
     breakpoint hits, no crash). Fixed: a new platform hook,
     `gdb_plat_intercepts(bp, db)` (declared in `src/ctl/gdbstub.c`), called
     only from `gdb_attach()`, the `Z`/`z` breakpoint handler and
     `gdb_detach()` - all three only once every CPU is already confirmed
     parked - instead of from `gdb_sync()`'s per-CPU, unsynchronized path.
     `#DB` now stays on for the whole gdb session once attached (hardware
     breakpoints, watchpoints and single-step all need it, and recomputing
     it per change bought nothing); `#BP` still turns on and off, but only
     from the `Z`/`z` handler.
  2. Bench report 19:29: with `#BP` always intercepted for the gdb
     session's duration (a consequence of fix 1 above), the *guest's own*
     INT3 (Linux's `text_poke`, Windows) started killing vslop too
     (`whp_exception()`'s re-injection left the next
     `WHvRunVirtualProcessor()` failing with
     `WHvRunVpExitReasonInvalidVpRegisterValue`). The pending-event write
     only set `EventPending`/`EventType`/`Vector`; added
     `InstructionLength = 1` for vector 3 (recalled from the public
     `WinHvPlatformDefs.h` layout, not checked against the real header -
     the part most likely to be wrong if this does not compile) and
     switched to always writing both the pending event and RIP registers
     in one call instead of conditionally.
  **Bench (2026-12-17 21:46):** `vslop.exe` does not compile
  (`InstructionLength` is not in `WHV_X64_PENDING_EXCEPTION_EVENT`), and
  `make test`'s test_nohost/test_net_thread lack the new
  `cpu_state_get/set` stubs. With that one line removed, fix 1 holds on
  WHP: 29 Linux and 13 Windows 11 sessions with 2 CPUs (hbreak and
  software-only), no crash. Fix 2 does not: WHP accepted none of seven
  ways to re-inject a guest's #BP (PendingEvent breaks the next run,
  PendingInterruption is refused), so a guest INT3 during a session with
  a software breakpoint still killed vslop. **Fixed on feature/gdb-int3
  (2026-12-18, run on WHP):** software breakpoints go into free debug
  registers on WHP (`GDB_CAN_SW_DR`), so #BP is not intercepted; past
  four the guest's INT3 is reported to gdb (WHP still takes no #BP back:
  type 6 refused too, ICEBP does not exit on the AMD host). Also: a stop
  on CPU 1 was answered with CPU 0's registers (gdb sends no Hg after a
  stop) - fixed; see docs/BENCH_REPORTS.md 2026-12-18 00:50.
- **Secure Boot (Stage 4b item 7): works on KVM and on WHP (Linux and Windows 11, 2026-12-19).**
  `-bios-vars FILE` turns the firmware's variable store into a CFI flash
  chip on the memory bus (`src/dev/dev_pflash.c`, QEMU pflash_cfi01's command
  set as OVMF's QemuFlash.c probes and uses it; glue in `src/dev/dev_fw.c`);
  FILE holds the store only (QEMU's OVMF_VARS format), saved a second
  after the last write and at exit. One image with a store, or split
  `-bios OVMF_CODE.fd -bios-vars copy-of-OVMF_VARS.fd` (laid out as QEMU's
  two chips). On KVM: shell `setvar` and Linux efivarfs writes survive a
  restart; Ubuntu 22.04's plain (non-SMM) `OVMF_CODE_4M.fd` + a copy of
  `OVMF_VARS_4M.ms.fd` boots shim -> GRUB -> signed kernel with "Secure
  boot enabled" and refuses the unsigned shell (`tests/test_uefi_flash.sh`,
  in `make test`; `tests/test_fw_vars.sh` unit test; fuzz target
  `pflash`). No EDK2 build is needed for that; `tools/build_ovmf.sh`
  builds one from a pinned tag (first run 2026-12-19, edk2-stable202411:
  builds, reproducible hashes, boots shim -> GRUB -> signed kernel with
  Secure Boot on KVM via `OVMF_CODE=... OVMF_VARS=... OVMF_NO_SHELL=1
  tests/test_uefi_flash.sh`; no UEFI shell in it - EDK2 drops it from
  Secure Boot builds). Without
  `-bios-vars` the image is plain memory as before (WHP: Linux via
  OVMF.fd boots on the new build, 2026-12-18). `-bios-vars` is in
  `-config` and `vslop_mgr.py` ("rw"). Old `-bios-vars` files (whole
  images) are refused with a note. Snapshots carry the store (section
  FWV, SNAP_VERSION 5; KVM-run: a load rolls a shell variable back and
  FILE follows). `-bios-vars-from T` (2026-12-18): while FILE does not
  exist, create it from the template T (e.g. OVMF_VARS_4M.ms.fd); for
  vslop_mgr.py, which cannot copy files. **On WHP (2026-12-18):** the
  flash works (OVMF.fd + `-bios-vars`: a shell variable survives a
  restart). **On WHP (2026-12-19, manager, MinGW build with libtpms):**
  split Ubuntu `OVMF_CODE_4M.fd` + `-bios-vars X -bios-vars-from
  images:OVMF_VARS_4M.ms.fd` (the bench's images folder has both files;
  the host manager takes `-bios-vars-from`): Ubuntu 24.04.1 live ISO
  boots shim -> GRUB -> signed 6.8 kernel, `mokutil --sb-state`
  "SecureBoot enabled", lockdown "integrity"; the win11 test disk
  (Windows 11 Home, `-tpm disks:win11.tpm`, BitLocker off, `-net
  user,model=e1000e`) boots with a new `disks:win11-sb.vars`,
  `Confirm-SecureBootUEFI` True, Get-Tpm TpmReady, no TPM errors logged,
  boots again from the same store (Windows added its "Windows Boot
  Manager" entry), and the old `-bios images:OVMF.fd` line still boots
  it (Secure Boot False). Exact lines: README "UEFI variables and Secure
  Boot".

Run on Windows + WHP (owner-run, 2026-12-17):
- Windows 11 23H2 **installed** and runs (local account via Shift+F10 and
  OOBE\BYPASSNRO); fast.com 1.4-1.7 Gbit/s down (peaks 2.6), 300-430 up.
- The owner's own Ubuntu 22.04 development VM (this machine, a VirtualBox VM
  with 3 snapshot images and a linked clone; disks in VirtualBox.xml) boots
  from `-hda DEV.vbox -vbox-snapshot "Snapshot 2"` to its desktop, mouse and
  keyboard working, files untouched. Fixed on the way: VirtualBox's global
  media registry, a base bigger than its snapshots, and an xHCI event ring
  above 4 GB that stopped all USB interrupts (tests/test_xhci.sh).
- The new text-mode renderer (built-in VGA font) looks right; the control
  port's screenshot works from another guest through 10.0.2.2.
- Paste for a Finnish guest: `-kbd fi` (a US guest needs none).
- From the stable instance (2026-12-17, agent-run through vslop_mgr.py and
  the control port; nothing pushed to the owner's console):
  - Windows 11 Home ran on ONE CPU with -smp 2 on every earlier run: WHP's
    default CPUID topology made CPU 1 a second package (Home: one package).
    Fixed (`src/core/cpu_topo.h`, shared with KVM): 2 processors, 2 cores.
  - NAT stall: no zero-window probe (RFC 1122 persist); a 1 GB download
    stopped for good with 256 KB waiting and the guest's window 0. Fixed;
    ten 1 GB downloads at 1.3-1.9 Gbit/s afterwards. Likely the cause of the
    "freeze after repeated fast.com runs" (owner confirmed it gone, 2026-12-17).
    `VSLOP_DEBUG=net` now dumps every connection every 5 s.
  - No PMU on WHP: counter MSRs kept writes, so Linux found a fake PMU and
    RDPMC #GP'd in __schedule() -> deadlock (seen with KVM inside the guest).
    Fixed (`src/core/cpu_pmu.h`). A guest on an older vslop.exe (the stable
    instance today) must not run `perf` or turn off the NMI watchdog.
  - First real runs: upload with the sender thread ~1.3-1.5 Gbit/s; control
    port keys/mouse/screen/regs/pause/resume; GDB stub (registers, memory,
    threads; a dropped session leaves the guest running); `-nested` (AMD,
    /dev/kvm in the guest, bootdemo passes under KVM in vslop); virtio-fs
    with Linux's driver (files, dirs, rename, 64 MB md5, links and `..`
    refused); Windows 11's viofs + WinFsp too (bench, 2026-12-17: files,
    folders, Unicode names, 64 MB both ways, read-only share; `.`/`..`
    fixed). Not yet: Linux boot test in the
    nested guest (it hung from the PMU bug; re-run after the fix).
- Plan (owner, 2026-12-17): this development VM moves into vslop as the
  "stable" instance (`-hda D:\VirtualVM\DEV\DEV.vbox`, `-net user,host`
  since builds of 2026-12-18 or later; plain `-net user` before),
  with `tools/vslop_mgr.py` on the host so the agent starts and drives test
  guests (always `-net user,nohost`) itself. Never run DEV in VirtualBox and
  vslop at the same time.
Run on Windows + WHP (owner-run, 2026-12-15/16):
- Ubuntu 24.04.1 desktop live ISO through OVMF (`-bios OVMF.fd -m 4096 -smp 2
  -usb -net user`) to a working desktop: SATA CD, USB mouse and keyboard,
  web pages, ping to internet hosts. The Linux `.vdi` disk of a VirtualBox VM
  boots unchanged. FreeDOS and GRUB on the built-in BIOS take keys with the
  APIC on. Seven Windows-only bugs were fixed on the way (docs/WHP_VERIFY.md
  item 5); `VSLOP_DEBUG=intr` and `VSLOP_DEBUG=xhci` trace interrupts and USB;
  `VSLOP_DEBUG=keys` logs where each key went and USB suspends, for long runs.
  Window keys: F11 reset, F12 release mouse, Ctrl+Shift+V types the clipboard (`-kbd fi`: Finnish/Swedish guest layout, also for the control port's `keys`); Ctrl+Shift+K switches that layout at run time (also the title-bar menu on Windows and the control port's `kbd us|fi`; title shows it; run on WHP 2026-12-17).
- Windows 11 23H2 installer ISO (`-bios OVMF.fd -m 8192 -smp 2 -usb -net user
  -tpm FILE`, 2026-12-16): setup starts, mouse and keyboard work, and its
  hardware check passes with vslop's TPM, no bypasses (LabConfig was not
  honoured). Installation not finished yet. Fixes on the way: unimplemented
  MSRs exit to vslop (`msr_exit()`; AMD DE_CFG and perf counters), CPUID hides
  the hypervisor, RTC periodic/update interrupts, xHCI EHB when ERDP is
  written before ERSTBA, real key events on the PS/2 path (Shift+F10; Alt+F4
  goes to the guest). `VSLOP_DEBUG=stat` prints where CPU 0 is every 2 s and,
  when the guest goes quiet with interrupts off, dumps code, registers and
  any Windows bug check frames (KeBugCheckEx code and parameters).
  Setup's devices without drivers: the e1000e and the std-VGA. Windows saw a
  0-byte disk because `-create` silently made a 0-byte file (NTFS reserves the
  whole size; not enough free space); `-create` now makes a sparse file and
  checks each step. `VSLOP_DEBUG=ahci` traces SATA commands.
Earlier single sessions:
- `bootdemo.img` and the FreeDOS 1.4 floppy (`144m/x86BOOT.img`, to the
  prompt) boot; F11 and F12 work. Built with the MinGW cross-compiler.
- The benchmark runs; results in `bench/README.md`.
- The BIOS fast path works: BIOS key polls went from 310 thousand to 10.2
  million per second, with bootdemo and FreeDOS behaving normally.
- Not reported on: commands inside FreeDOS, clean window close, the mouse in
  a guest, mode 13h.

Run on Windows by the test bench (2026-12-17): Linux direct boot (`-kernel`,
APIC + 2 CPUs and `-noapic`) to a shell over `-serial tcp:`. Written but never
run on Windows: Linux from
an ISO through the built-in BIOS to a shell (GRUB's menu works; the IDE CD
path after the string I/O fix is untried), `build.bat`. (The CPU count
inside an `-smp 2` guest is checked: Windows 11 sees 2 cores, 2026-12-17.)

Run on Windows by the test bench (2026-12-17): DOS hard disk boot, the PS/2
mouse with CuteMouse (moves and clicks), mode 13h, Alt/Ctrl combinations.
Not demonstrated anywhere: ISO boot through the built-in BIOS on WHP,
string I/O on WHP (`io_string()`).

Device status in one line each (Linux/KVM):
- PIC, PIT, port 61h: the only interrupt path, for every guest.
- i8042: keys arrive as scan codes on IRQ1 (DOS via INT 09h, and Linux);
  INT 09h now tracks Shift/Ctrl/Alt/Caps/Num into BDA 0417h/0418h and
  applies the Alt/Ctrl key-word convention (fixed 2026-12-17); no mouse
  movement through it yet.
- COM1: transmit, receive and interrupts.
- CMOS/RTC: works for Linux; reports host local time (docs/QUESTIONS.md 9).
- VGA CRT controller: display start and cursor (Linux text console).
- PCI config space with i440FX/PIIX3 and a PIIX3 IDE controller
  (`src/dev/dev_pci.c`); ATA disk + ATAPI CD on it (`src/dev/dev_ata.c`), PIO and
  bus-master DMA (BAR4).
- RAM: any size (`-m`), up to 3 GB below 4 GB and the rest above 4 GB.
- Memory-mapped device bus (`bus_add_mmio()`); on Windows through WinHvEmulation
  (compiles, never run).
- APIC: local APIC in the hypervisor (KVM split irqchip; WHP xAPIC
  emulation), I/O APIC in `src/dev/dev_ioapic.c`, ACPI MADT in `src/dev/dev_acpi.c`,
  MP table. `-noapic` turns it off. F-segment layout (MP, RSDP, SMBIOS,
  BIOS code) in `src/dev/fseg_layout.h` (WP-E1, 2026-12-18): the MP table
  has its own area at F4000h sized for 64 CPUs (before, from -smp 2 the
  RSDP overwrote its end and non-ACPI kernels fell back to one CPU); the
  I/O APIC id is `ioapic_id()` (the CPU count up to 14, else 0 as QEMU),
  the same in the register, MP table and MADT; MSI/MSI-X capability
  headers are read-only to the guest. `tests/test_fw_tables.sh` (-smp
  1..64, checksums, no overlaps, cap headers); `tests/test_linux_boot.sh`
  boots Ubuntu's kernel (build/ubk/vmlinuz) with `acpi=off` at -smp 4/16
  through the MP table on KVM. Runs on KVM; the WHP side is written and
  compiles but has never run (docs/WHP_VERIFY.md item 5).
- Several CPUs: `-smp N`; one thread per extra CPU, one device lock. Runs on
  KVM; WHP side written, never run.
- UEFI: `-bios OVMF.fd` (KVM-tested; Windows written, never run). fw_cfg in
  `src/dev/dev_fwcfg.c`, power management/PM timer in `src/dev/dev_pm.c`; ACPI FACS,
  FADT, DSDT (hand-built AML) and MADT in `src/dev/dev_acpi.c`.
- VirtualBox disks: `.vdi` (dynamic and fixed) read and written in place
  (`src/disk/disk_vdi.c`, `tests/test_vdi.sh` against qemu-img). Snapshots
  (chains of differencing images): `-hda MyVM.vbox` or the newest `.vdi`
  runs the current state, writing only the newest image; `-vbox-snapshot
  NAME` starts from an older one with writes in memory; an image with
  children is never written. `.vbox` reader in `src/disk/disk_vbox.c`;
  `tests/test_vdi_chain.sh` (generated chains, own reference reader), fuzz
  target `vdi` covers chains and `.vbox` files. Not yet tried with images
  VirtualBox itself made.
- Disk safety (2026-12-18, branch feature/disk-safety; after the owner's
  D: filled and a guest's file system was corrupted by the I/O errors):
  `src/disk/disk_guard.c`. A host write failure on the hard disk (full
  drive or any error) no longer reaches the guest: the IDE (PIO, BM-DMA)
  or AHCI (DMA, NCQ) command is held busy (`AtaChan.held`,
  `AhciPort.held`), the machine pauses (`disk_hold` in `ctl_held()`, CPU 0
  parks in `ctl_cpu0_point()`), the console/window title/`stat` say why,
  and the held write is retried every 5 s (or on `resume`) and then
  completed. `-werror report` gives the old behaviour. `-disk-reserve MB`
  (default 2048, 0 off): pause before writing when the image's drive has
  less free (`host_free_space()`, checked every 2 s / 64 MB), auto-resume
  when space returns. INT 13h writes cannot wait (error + console note);
  `-bios-vars`/`-tpm` saves retry every 5 s; snapshot save refuses when
  the drive lacks room. VDI block allocation is crash-safe (block data,
  then nalloc, then map entry; free slots reused). TRIM: IDENTIFY words
  69 (DRAT only), 105, 169 when writable; DSM TRIM over DMA (IDE, AHCI;
  no queued TRIM); raw images get holes (`host_punch()`: fallocate /
  FSCTL_SET_ZERO_DATA), VDI whole blocks are unmapped (ZERO in a
  differencing image). `vslop -compact IMAGE` (raw: holes; VDI: drops zero
  blocks, moves the rest down, truncates). Tested: `tests/test_disk_guard.sh`
  (ASan+UBSan: a failed write at every step of VDI allocation/TRIM, once
  and from there on, image reopened each time; held/retried/resumed
  writes on IDE and AHCI; reserve; TRIM through both controllers; compact
  checked by qemu-img), fuzz targets vdi/ide/ahci, and on KVM
  (`tests/test_disk_safety_linux.sh`): Alpine's blkdiscard on AHCI, IDE
  and a VDI frees 32 MB on the host drive, `-compact` shrinks the VDI;
  under RLIMIT_FSIZE the guest's 16 MB write pauses the VM (`stat`),
  resumes by itself 3 s after the limit is lifted, no guest I/O error,
  MD5 intact. On WHP (2026-12-18, Ubuntu 24.04 live through the manager,
  1 GB raw scratch disk): Linux sees discard (2 GB max), blkdiscard of
  128 MB then reads zeros, mkfs.ext4 + fstrim trims 953 MB with a file's
  MD5 intact after remount; `stat` shows "host drive D:\: N MB free"
  (GetVolumePathNameW + GetDiskFreeSpaceExW work). **Not run on WHP:** a
  really full drive, the reserve pause, `-compact`, the window title, and
  the host-side allocated size after a punch (the manager shows nominal
  sizes only); the host's old vslop_mgr.py refuses `-werror` and
  `-disk-reserve` until reinstalled. The default 2 GB reserve pauses a VM
  whose image's drive has less free than that. `disks:dsafe.img` (1 GB
  sparse scratch) is left on the bench; the manager cannot delete it.
- Display: std VGA in `src/dev/dev_vga.c` (PCI 00:02.0, 1234:1111): DISPI modes
  8-32 bpp, 16 MB framebuffer mapped as RAM through `hv_map_ram()` (KVM slot /
  WHvMapGpaRange). OVMF draws at 1280x800 on KVM; `-screenshot` saves it.
  Windows window display written, never run.
- Screen pictures (`src/dev/dev_display.c`, 2026-12-17): `display_render()`
  draws text (built-in 8x16 VGA font, `src/dev/font_vga16.h`, MIT/X11-licensed
  u_vga16 via `tools/make_font.py`), mode 13h and the framebuffer for every
  display and `-screenshot`/`screen` (now text mode too). Unit-tested
  (`tests/test_display.sh`). The Windows window now draws text and 13h
  through it (`-gditext`: the old GDI/Consolas path): compiles, **untested
  on WHP**. Linux window `-display sdl` (`src/ui_sdl.h`, SDL2 optional,
  `tools/fetch_sdl2.sh` for headers without root): tested only under SDL's
  dummy driver, **never run with a guest on KVM or on a desktop**.
- AHCI (`src/dev/dev_ahci.c`): ICH9 SATA at 00:03.0; `-ahci` (default with
  `-bios`) puts -hda/-cdrom on ports 0/1 instead of IDE; ATA/ATAPI commands are
  dev_ata.h's; NCQ, MSI. Runs on KVM (OVMF, Linux; `tests/test_ahci.sh`).
  WP-J (2026-12-19): a PxCI write runs at most 4 MB of commands itself,
  the rest on a worker thread that lets go of the device lock every 4 MB
  (resets/ST off/snapshot load drop a command it let go for: per-port
  `gen`); per-port buffers. `tests/test_ahci_worker.sh` (threads, TSan),
  `tests/test_disk_safety_linux.sh` part 4 (KVM). Not run on WHP.
- Network (`-net user`): e1000e (82574L) at 00:04.0 in `src/dev/dev_e1000e.c`
  (both transmit queues since 2026-12-17: Windows' driver with RSS on put
  some flows on queue 1, which vslop ignored - a third of DNS queries and
  some connections were lost; fixed in 4dcbd1b);
  user-mode NAT in `src/net/net_user.c` (ARP/DHCP/ICMP to the gateway, UDP + DNS,
  TCP proxy) over `host_sock_*()` platform functions. Runs on KVM with Linux's
  e1000e (`tests/test_net.sh`, needs build/test-alpine.iso; CI). Guests that
  load it crashed more often here than with QEMU's e1000e: nested-KVM noise or
  a device bug, CI will tell. Winsock side compiles, never run.
  Speed (2026-12-16): IPv4 TCP TSO packets go to the NAT whole, one host
  send() and one ACK per transmit batch, window scaling with buffers that
  grow to 256 KB. `tests/bench_net.c` (`make bench`, no hypervisor) drives
  card + NAT like a guest over loopback: upload 95 -> about 2000 MB/s, exits
  and interrupts per MB down 4x. Not yet measured in a real guest.
  Sender thread (2026-12-17): guest -> host TCP data is copied into the
  connection's ring on the vCPU and sent by one NAT thread
  (`nu_sender_main()`), so the guest no longer waits in the host's send()
  (~30 us per 16 KB on WHP); the rules for what it may touch are at the top
  of `net_user.h` and in SECURITY.md ("The NAT's sender thread"). Inline
  sends as before if the thread cannot start. `tests/test_net_thread.sh`
  (in `make test`) runs it under load with ASan/UBSan and TSan. Compiled
  for Windows, never run there.
- virtio-blk (`-hd-bus virtio`, 2026-12-19, branch feature/virtio-blk;
  `src/dev/dev_virtio_blk.c`): the hard disk (`-hda`) on a virtio-blk
  device at 00:07.0 (1AF4:1042) instead of AHCI/IDE; the CD stays on
  AHCI/IDE. `-hd-bus ide|ahci|virtio` (`hd_bus()` in bios_disk.h; default
  unchanged: AHCI with -bios, else IDE; compile-time `-DHD_BUS_DEFAULT=2`
  for a test build), in `-config`, vslop-manager Settings ("Hard disk
  controller") and vslop_mgr.py. Same disk layer as the others (raw, VDI,
  chains); features SEG_MAX, SIZE_MAX, BLK_SIZE, TOPOLOGY (4 KB physical),
  FLUSH (really fdatasync: `disk_flush()`), DISCARD + WRITE_ZEROES (holes
  in raw images, `disk_discard()` for VDI; not offered read-only), RO,
  EVENT_IDX, GET_ID ("VSLOP-VD-0001"); no MQ, no INDIRECT. Disk-full:
  a refused write holds the request (machine paused via disk_guard,
  retried), as AHCI. Per kick at most 32 MB / one queue's worth, the rest
  from `machine_poll()` (`vblk_poll()`). Snapshots: section VBK0, save
  refused while a request is held. Built-in BIOS: INT 13h reads the same
  image, so it boots too. Tested: `tests/test_virtio_blk.sh` (111 checks,
  hostile requests, ASan+UBSan), fuzz target `virtio_blk` (5 min, 3 M
  runs, clean), `tests/test_virtio_blk_linux.sh` on KVM (Alpine: ext4 +
  MD5, fstrim/blkdiscard free host space, VDI + `-compact`, full-drive
  pause/resume, OVMF boot; 128 MB write+fsync 0.57 s vs AHCI 0.46 s -
  AHCI's FLUSH CACHE is a no-op, virtio's syncs). WHP (2026-12-19, test
  build with `-DHD_BUS_DEFAULT=2`, Ubuntu 24.04 live, 2 GB scratch
  `disks:vblk.img`): vda, serial, discard 2 GB, write-zeroes 32 MB, write
  back; mkfs.ext4, 256 MB file MD5 equal after remount, fstrim 1.6 GB,
  discard and write-zeroes read back zeros. Windows: viostor is on the
  guest tools disc (install.ps1 makes it a boot driver; README "Moving
  Windows to virtio-blk"), **never run in a Windows guest**.
- virtio-net (**the default since 2026-12-18**: `-net user`; `,model=e1000e` for the Intel card - a Windows guest needs NetKVM from `-guest-tools` first; `src/dev/dev_virtio_net.c`, 2026-12-18,
  branch feature/virtio-net): in the e1000e's place (00:04.0, 1AF4:1041)
  behind the same NAT; CSUM/GUEST_CSUM, HOST_TSO4/6, GUEST_TSO4 (the NAT
  sends up to 64 KB TCP frames to it: `net_card_tso_max()`), MRG_RXBUF,
  EVENT_IDX (added to `dev_virtio.h`: `virtq_set_notify()`,
  `virtq_push_id()`/`virtq_kick_guest()`); kicks off while a transmit batch
  runs, receive kicks always off. Tested: `tests/test_virtio_net.sh` (190
  checks, hostile packets, ASan+UBSan), fuzz target `virtio_net` (5 min,
  3 M runs, clean), `make bench` with `-virtio` (exits per MB: upload 79 ->
  16, download 48 -> 16), KVM: `NET_MODEL=virtio tests/test_net.sh`
  (Alpine's virtio_net: DHCP, ping, DNS, 16 MB down and up, MD5s match).
  WHP (2026-12-18, test build with `-DVNET_DEFAULT=1` through the manager;
  the old host manager refuses `model=`): Ubuntu 24.04 live's virtio_net,
  DHCP, offloads on. Against speed.cloudflare.com, beside the e1000e in the
  same session: 50 MB up in 325-555 ms (e1000e 341-425), 25-99 MB down at
  63-260 MB/s (e1000e 76-222) - the internet path, not the card, is the
  limit at these sizes - but VM exits per MB (VSLOP_DEBUG=net) fell from
  ~440 to ~33 up and ~140 to ~9 down, so the vCPU does far less for the
  same bytes. Windows' NetKVM: on the guest tools disc
  (vslop-tools-netkvm.iso on the share), never run in a guest.
- USB (`-usb`): xHCI at 00:05.0 (`src/dev/dev_xhci.c`, 1B36:000D), HID tablet and
  boot keyboard (`src/dev/usb_hid.c`); keys go to the USB keyboard while the guest
  reads it, else PS/2. OVMF and Linux use it on KVM (`tests/test_usb.sh`).
- Default RAM is 512 MB for every boot path.
- `-noapic` and PCI interrupts (2026-12-19): the built-in BIOS (and
  `-kernel`) routes PIRQ A-D to IRQ 10/10/11/11 (ISA bridge 60h-63h),
  sets each function's interrupt line, marks 10/11 level-triggered in the
  PIIX ELCR (4D0h/4D1h, now modelled in `src/dev/pic_pit.c`; snapshot PIC
  section gains the two bytes) and writes a `$PIR` table at F4800h
  (`pci_bios_route()` in `src/dev/dev_pci.c`); only without the APIC.
  `tests/test_fw_tables.sh` checks it, `tests/test_pirq_linux.sh` (KVM):
  Alpine `-noapic` finds INT A -> IRQ 11 and a virtio disk works on
  XT-PIC. Not run on WHP. Known gaps: network: owner measured 1.1 Gbit/s
  down, 310 Mbit/s up on Windows 11/WHP before the speed work above;
  after it (2026-12-17) 1.4-1.7 Gbit/s down (peaks 2.6), 300-430 Mbit/s up.
  Upload is bounded by per-packet cost: one 16 KB TSO packet per transmit
  pass, ~7 MMIO exits of 5-8 us each (half of it Microsoft's instruction
  emulator) plus a ~29 us host send() on the vCPU thread (VSLOP_DEBUG=net).
- **Fixed (owner confirmed, 2026-12-17):** a Windows 11 guest froze on
  WHP after several fast.com runs in a row. Cause: the NAT's missing
  zero-window probe (above). If a network stall comes back:
  `VSLOP_DEBUG=stat,net` and the control port's `stat`/`regs`.
- TPM 2.0 (`-tpm FILE`): CRB at FED40000h (`src/dev/dev_tpm.c`) with libtpms
  behind it (commands on a worker thread off the device lock since WP-J,
  2026-12-19; START reads 1 until done), ACPI `TPM2` + DSDT `MSFT0101`, permanent state in FILE. Only in
  builds linked with libtpms + OpenSSL 3 (then GPLv3, README.md); Linux:
  `tools/fetch_libtpms.sh`, Windows/MinGW: `tools/build_mingw_tpm.sh`,
  both from `tools/third_party.lock` (pinned + SHA-256; 2026-12-18:
  libtpms 0.10.3 on both, OpenSSL 3.5.10 LTS + TRE 0.9.0 for MinGW;
  CVE-2025-49133 and the 2026-12 libtpms advisories fixed; 0.9.x state
  files load, and 0.10.3-written ones load in 0.9.x; on WHP the bench's
  Windows 11 kept its 0.9.6-made `disks:win11.tpm`: `Get-Tpm` TpmReady +
  TpmOwned, lockout counter 0, no TPM errors logged).
  Unit test (`tests/test_tpm.sh`, also under Wine with `TPM_WINE=1`); on
  WHP Windows 11 setup finds and uses it (2026-12-16). Needs the APIC (ACPI)
  to be found. Physical presence (PPI 1.3, 2026-12-17): the QEMU/OVMF
  interface - a 400h-byte area at FED45000h kept across resets, fw_cfg
  `etc/tpm/config`, and an SSDT with the PPI + memory clear `_DSM`
  (`src/dev/tpm_ppi.asl`, compiled into `src/dev/tpm_ppi_aml.h` by
  `tools/make_tpm_ppi.py`; `tests/test_tpm_ppi.sh` runs it in acpiexec).
  Without it Windows logged TPM event 15 (STATUS_OBJECT_NAME_NOT_FOUND, the
  missing `_DSM`) whenever something asked about the TPM, and `Get-Tpm`
  failed (0x80284001); on WHP with it (2026-12-17): no event 15, `Get-Tpm`
  TpmReady, `tpmtool` "PPI Version: 1.3". Linux's `tpm_crb` + `tpm_ppi`
  on KVM (Ubuntu's kernel; Alpine's has no TPM drivers): direct boot and
  OVMF (measured boot: PCRs 0/7 and the event log), and a Clear requested
  from Linux, confirmed at OVMF's prompt with F12, "5 0: Success"
  (`tests/test_tpm_ppi_linux.sh`). Not tried: Windows' tpm.msc "Clear TPM"
  (would reset the test disk's TPM). `VSLOP_DEBUG=tpm` traces every command.
- Security: `SECURITY.md` holds three reviews (2026-12-16; 13 findings plus
  4 from a second pass; a third on 2026-12-18 of the 2026-12-17 additions
  and the host-side tools, R3-1..9). Fixed: SEC-001/002 (host memory writes
  through INT 13h and fw_cfg DMA), 003, 004, 005, 007, 008, 010, 012,
  NEW-1..4, R3-1..6, SEC-009 (WP-G, below) and SEC-006 (the e1000e's
  transmit doorbell last, 2026-12-19: 1024 descriptors / 4 MB per write); the rest open (current
  list in SECURITY.md). All guest
  memory access goes through `src/core/guest_mem.h`. I/O device fixes
  from the external review (WP-E2, 2026-12-18; SECURITY.md "I/O device
  fixes"): virtio-net gso_size floor 64, e1000e TSO TCP header length,
  xHCI commands with no device context, IDE SRST/EXECUTE DIAGNOSTIC drop a
  pending DMA (`ata_select()`), `disk_rw()` 32-bit byte count, virtio GPU
  render converts outside the lock; unit tests only, no guest-visible
  change expected. Fuzz harness in
  `tests/fuzz/` (`make fuzz`, clang from `build/toolchain/`; run single
  inputs under `setarch -R`, clang 14's ASan crashes at start otherwise
  about one run in four here); each reproducer in `tests/fuzz/repro/` must
  run clean. README starts with a warning that vslop is not a safe
  boundary. `docs/security.html` explains SEC-001/002 as a tutorial (cause,
  impact, other languages, rules for C); read it before writing device code.
- Control-plane transports (WP-F, 2026-12-19, branch wp-f-transport):
  `-control pipe:NAME[,token=T]` beside a TCP port (one session at a time:
  a login on the other listener gets `ERR busy`), Windows `\\.\pipe\vslop-NAME` (attach_win.h's
  DACL, first instance, no remote clients; owner = `-attach-owner`),
  Linux AF_UNIX 0600 in `$XDG_RUNTIME_DIR` (or a path; peer uid
  checked); no token on a pipe unless given (vslop greets first);
  `host_local_*()` in control.h's contract. `-serial tcp:PORT,token=T`
  (first line) and `-serial pipe:NAME`. A token the owner gave is never
  printed. vslop-manager gives every VM `-control pipe:ID` (Reset, Shut
  down through it) and passes only stdin/stdout handles to its children
  (`spawn_with()`). `vslop_ctl.py pipe:NAME|unix:PATH`, token `none`;
  gdb-proxy loopback only. `vslop_mgr.py`: `list` shows `token *`, new
  `token NAME`, forced serial token for builds that know it.
  `vslop_serial.py --token`, `mgr:` fetches it. Tested: test_control,
  test_control_net (Linux + `CONTROL_WINE=1` named pipes with
  `tests/test_pipe_client.c`), test_mgr, test_serial_wait, manager
  `--selftest` (Reset through a pipe), a KVM guest. **Not run on WHP /
  real Windows** (pipe DACL enforcement, the manager's pipe use, Python's
  Windows pipe client); the host's vslop_mgr.py must be reinstalled for
  `list`/`token`/serial tokens (the new clients still read the old one).
- Control port (`-control [ADDR:]PORT[,token=SECRET]`, `src/ctl/control.c`):
  a TCP line protocol for another program - an agent in a second vslop
  guest, through 10.0.2.2 - to type, click, take screenshots (PNG), read
  the text screen, CPU 0's registers and guest memory, pause/resume, reset,
  and switch `VSLOP_DEBUG` traces at run time (`debug`). Token required;
  127.0.0.1 by default. Client: `tools/vslop_ctl.py`. Register reads and
  `stat` run on CPU 0's thread (`ctl_cpu0_point()` in each platform's loop);
  pause parks every CPU there and in `ctl_ap_point()`. COM1 over TCP (`-serial
  tcp:[ADDR:]PORT`, `src/ctl/serial_tcp.c`): back-pressure through the UART's
  THRE/TEMT bits (`com1_tx_room`, `com1_tx_resume` in src/dev/uart.c).
  Tested without a hypervisor (2026-12-16): the protocol on the machine
  model (`tests/test_control.sh`, ASan+UBSan), real sockets and threads end
  to end with the Python client (`tests/test_control_net.sh`; Linux, and
  the Winsock code under Wine with `CONTROL_WINE=1`), a fuzz target
  (`tests/fuzz/fuzz_control.c`). **Never run inside vslop on KVM or WHP**:
  the CPU loop hooks, pause, `regs`/`stat` through the hypervisor, and
  `-serial tcp:` with a real guest driver are untested on both.
- GDB stub (`src/ctl/gdbstub.c`, 2026-12-16): the control port's `gdb` command
  stops every CPU and switches the connection to GDB's remote protocol;
  `tools/vslop_ctl.py ... gdb-proxy PORT` (or `gdb-stdio`) for stock gdb.
  One thread per CPU, x86-64 target description with CR0-4/CR8/EFER and
  segment bases, memory through the selected CPU's page tables (walked in
  gdbstub.h over guest_mem.h; `monitor phys`), Z0 (INT3 in guest RAM), Z1,
  Z2, Z4 (debug registers), c/s/vCont (a step moves one CPU), ^C, D/k
  (detach, never kill). Stopping uses the control port's stopping point:
  `ctl_park_step()` saves a CPU's registers on its own thread when it parks
  and writes back gdb's changes when it leaves; `gdb_sync()` applies the
  debug set-up before each guest entry (KVM: `KVM_SET_GUEST_DEBUG`,
  `KVM_EXIT_DEBUG`; WHP: `ExceptionExit` + exception bitmap for #BP/#DB,
  TF, DR0-3/DR7, `WHvRegisterPendingEvent` to hand the guest's own
  exceptions back). Nothing is intercepted unless a debugger has asked; on
  WHP `ExceptionExit` is only switched on with `-control`. Tested without a
  hypervisor (2026-12-16): `tests/test_gdb.sh` (unit tests on the stub
  platform with ASan+UBSan; then stock gdb 12 in batch mode through the
  proxy against `tests/test_gdb_net.c`, a simulated two-CPU machine:
  registers, memory through 4-level tables, break, continue, stepi, hbreak,
  register write, monitor, threads, detach; `GDB_WINE=1` repeats it with the
  Windows build of the socket side under Wine), and `tests/fuzz/fuzz_gdb.c`.
  **On WHP (test bench, 2026-12-17):** 1 CPU - connects, reads registers
  and memory, hbreak/continue/watchpoints all work (Linux, DOS); DOS real
  mode: a breakpoint is hit but the stub reports RIP without CS's base, so
  gdb does not recognise its own breakpoint there (expected - QEMU does
  the same for real mode; a `monitor` note would help). 2 CPUs: software
  breakpoints, several continues and stepi all work; **hbreak (or a
  software break) then continue crashed vslop outright**
  (`WHvRunVirtualProcessor` failing with `WHV_E_INVALID_VP_STATE`) -
  always on the CPU that had *not* hit anything, which was sitting halted
  (idle HLT) when the other CPU stopped. Cause: `gdb_sync()` re-applies
  debug registers to every CPU before its next entry whenever any
  breakpoint/watchpoint changes anywhere (`gdbstub.h`'s "one bitmap for
  the partition, the same from every CPU"), including a CPU currently
  suspended in HLT by WHP's own bookkeeping
  (`WHvRegisterInternalActivityState.HaltSuspend`, the same flag
  `hv_intr_inject()` already had to clear to wake CPU 0 for a real
  interrupt) - writing registers to it while marked so left it unable to
  run again. Fixed (`whp_clear_halt()` in `vslop.c`, called from
  `gdb_plat_set()` and `gdb_plat_debug()`): clear that flag first, the
  same precedent. Bench re-run (2026-12-17 19:29): still crashed; the
  real cause was the exception bitmap being changed while another CPU
  runs, fixed in cccd5c0 and verified on WHP at 21:46 (see "two more
  crash bugs" above). The guest's own INT3 during a session and `stepi`
  on a halted CPU never reporting (really: the wrong CPU's registers
  after a stop) are fixed on feature/gdb-int3 (2026-12-18, WHP); real
  mode reports CS base + IP (`monitor realmode off`). Open questions from before the first real run, still open: TF leaking
  into a stepped PUSHF on WHP.
- Nested virtualization (`-nested`, 2026-12-17): WHP's
  `WHvPartitionPropertyCodeNestedVirtualization` before setup (refused
  clearly with the HRESULT; needs the APIC), CPUID VMX/SVM only with the
  option on both hosts (`src/core/cpu_nested.h`; on KVM the host's
  `kvm_intel`/`kvm_amd` needs `nested=1`), a note if a VMX/SVM MSR reaches
  `msr_exit()`. Research and sources in docs/WHP_VERIFY.md item 8 (AMD
  needs Windows 11 / Server 2022+; the owner's Ryzen 7800X3D on Windows 11
  qualifies). Unit test `tests/test_nested.sh`; in-guest check
  `tools/nested_check.sh`. **Never run on WHP or KVM** (no `/dev/kvm` here
  when written). Without `-nested`, KVM guests no longer see the host's
  VMX/SVM (before, they did when the host had nested=1).
- **No host access by default (2026-12-18, owner's decision, WP-A of
  docs/REVIEW_PLAN.md; SEC-011 fixed):** `-net user` now behaves as the
  old `-net user,nohost` (`src/net/net_nohost.c`: 10.0.2.2, 127/8 and
  every address the host owns refused, `host_addr_is_local()` cached 2 s;
  TCP reset, UDP and ping dropped; DNS through 10.0.2.3 works).
  `-net user,host` opens the host (`net = user,host`; vslop-manager
  Settings "Guest can reach this computer"); `,nohost` is still accepted;
  both together refused. **The stable instance must run with
  `-net user,host`** once it uses a build with this change.
  `-net user,restrict=internet` (manager: "Block the local network")
  refuses RFC 1918, 169.254/16, 100.64/10, 192.0.0/24, 198.18/15 too, in
  and out (DNS via 10.0.2.3 still works); the LAN stays open by default.
  NAT host-socket limits in `net_user.c` (`nu_tcp_admit()`,
  `nu_tcp_evict()`, `nu_udp_evict()`; fields of `nu`): 1024 TCP (LRU reset
  after 10 s quiet, else refuse), 128 connecting, 100/s in bursts of 400
  (SYN left unanswered), 512 UDP (LRU close); `nu_sockets_open()` for a
  later shared descriptor budget. ISNs from `host_random()` (declared in
  `core/base.h` too). `vslop_mgr.py` keeps forcing `,nohost`, refuses
  `,host`, passes `restrict=internet`. Tested: `tests/test_nohost.sh`
  (296 checks), `tests/test_net.sh` on KVM with both cards (`,host` run +
  a default run where 10.0.2.2 is refused), test_mgr, test_manager +
  `--selftest` under Wine, fuzz `net` 60 s. `make bench`: per-MB costs
  unchanged. **Not run on WHP.** The control port has `poweroff` (vslop exits as on the
  guest's ACPI S5); unit-tested only.
- Instance manager (`tools/vslop_mgr.py` + client `tools/vslop_mgrctl.py`,
  2026-12-17): runs on the Windows host; the agent in the stable development
  guest uploads builds, starts/stops test instances (forced to
  `-net user,nohost`, files only in `--images`/`--disks`/the instance's
  folder, `--protect` for the stable disk) and drives them through their
  control ports at 10.0.2.2. README "Running test instances from a guest".
  Tested on Linux only (`tests/test_mgr.sh`: a fake vslop and build/vslop;
  the PE check with build/vslop.exe); **never run on Windows** (process
  flags, junctions, Windows path checks, `poweroff` on WHP).
- VM manager and config files (2026-12-17): `-config FILE` (both builds,
  `src/core/vslop_config.c`) turns `key = value` lines into argv entries in
  place of `-config FILE`, so main()'s parser reads them; keys are the
  existing option names only (no `-config`, no `-create`), paths relative
  to the file, 64 KB / 4096 bytes a line / 256 options, UTF-8. vslop.exe
  now carries a manifest (`src/vslop.rc`, `src/vslop.manifest`) setting the
  UTF-8 process code page (Windows 10 1903+) so UTF-8 paths reach
  CreateFileA(); Wine 6 ignores it, so non-ASCII paths are untested.
  `vslop-manager.exe` (`src/manager_win.c`, dialogs in `src/manager.rc`,
  logic in `src/manager_core.h`): a library of VM folders (`vm.cfg`,
  `manager.cfg` for debug flags and extra options, disk, TPM state,
  `console.log`, `running.pid`), New VM with OS presets and `vslop -create`,
  Settings for every option, Start (CreateProcessW, `-config`, output to
  console.log, VSLOP_DEBUG in the environment, one VM per disk), Stop
  (WM_CLOSE to the VM's window, then terminate on confirmation), Reset over
  the control port, Log (tails console.log), Delete, Import from VirtualBox
  (.vbox; refuses DOCTYPE/entities and snapshot disks). Tested: unit tests
  with ASan+UBSan (`tests/test_config.sh`, `tests/test_manager.sh`), and
  `vslop-manager.exe --selftest` under Wine with a stand-in child
  (`tests/test_mgr_child.c`): create, save/load of every setting, quoting
  against CommandLineToArgvW, start, console.log, environment, working
  folder, WM_CLOSE stop, disk-in-use refusal, import, delete; window
  pictures in `build/manager-test/lib/*.bmp`. **Never run on Windows**, and
  the MSVC build (build.bat, CI) has not been compiled yet. Shared folders
  are written as `share = ...` lines, which vslop refuses until `-share`
  exists; there is no second hard disk option (`-hdb`) yet, so the
  manager has none either.
- Shared folders (`-share TAG=DIR[,ro][,reserve=MB]`, 2026-12-17; WP-J
  2026-12-19: `,reserve=MB` free-space floor -> ENOSPC, one host descriptor
  budget with the NAT in `src/core/fd_budget.c` -> ENFILE, ASCII case
  folding on Windows hosts; vslop_mgr.py passes `,reserve=` since
  2026-12-19, the host's copy once reinstalled): virtio 1.x PCI
  transport in `src/dev/dev_virtio.c` (modern only, split queues, MSI-X + INTx;
  reusable: virtio-serial can sit on it) and virtio-fs (1AF4:105A, one
  device per share at slots 08h-0Fh) with a FUSE server in
  `src/dev/dev_virtiofs.c` over a host file system contract implemented by
  `src/host/host_fs_posix.c` (openat/O_NOFOLLOW walks) and `src/host/host_fs_win.c`
  (NtCreateFile relative to the parent handle, FILE_OPEN_REPARSE_POINT).
  MSI-X helper added to `dev_pci.h` (`pci_add_msix()` etc.). Threat model
  and defences: SECURITY.md "Shared folders". Tested without a hypervisor:
  `tests/test_virtiofs.sh` (in `make test`, ASan+UBSan, about 760 checks
  incl. the escape suite; `VIRTIOFS_WINE=1` runs the Windows build under
  Wine 6, where reparse points cannot be tested), fuzz target
  `tests/fuzz/fuzz_virtiofs.c`. **Never run with a real guest driver** on
  KVM or WHP: `tests/test_virtiofs_linux.sh` (Linux's virtiofs module,
  needs /dev/kvm and build/test-alpine.iso) is written but not run.
  On WHP (bench, 2026-12-17) both Linux's driver and Windows 11's viofs
  + WinFsp work (see "Run on Windows + WHP"); for Windows, READDIRPLUS
  had to give `.` and `..` the directory type (they were listed as files
  and broke recursive deletes; fixed in 2c42065).
- Guest tools disc (`-guest-tools [FILE]`, 2026-12-17): a second,
  read-only CD drive (AHCI port 2 / IDE secondary slave, its own serial
  number) with virtio-win's viofs and viogpudo drivers, WinFsp and an
  install script (`tools/make_guest_tools.py`). The drive: tested on KVM
  through OVMF (`tests/test_guest_tools.sh`). The disc's install script:
  **never run in a Windows guest**; on WHP it needs the owner to copy
  vslop-tools.iso into the bench's images folder and the new
  `vslop_mgr.py` (it knows `-guest-tools`).
- virtio GPU, 2D (`-vga virtio`, `src/dev/dev_virtio_gpu.c`, 2026-12-17,
  merged into bootstrap): the std-VGA at 00:02.0 becomes QEMU's
  virtio-vga (1AF4:1050; BAR0/BAR2 and the VGA ports kept, virtio
  registers and MSI-X in BAR4), so a guest has one display: the VGA until
  a driver runs (DRIVER_OK), then the scanout - black while the driver
  has none (2026-12-19: before, a scanout turned off - Linux's screen
  blank/DPMS off, `echo 4 > fb0/blank` - showed the VGA's stale picture,
  e.g. GRUB's, which looked like a frozen guest; KVM test in
  `tests/test_virtio_gpu_linux.sh`; control port `stat` has a
  `virtio-gpu:` line: status, scanout, commands, errors). Control queue (display info
  1280x800, create/unref, attach/detach backing, set scanout, transfer,
  flush) and cursor queue (the guest's pointer image drawn by vslop on
  top); `display_frame()`/`display_take_dirty()` in `src/dev/dev_display.c`
  report what a flush changed. No 3D, EDID, blobs, resize. Tested: unit
  test with hostile requests (`tests/test_virtio_gpu.sh`, ASan+UBSan),
  fuzz target `virtio_gpu`, OVMF shell on it (KVM), Alpine's virtio_gpu
  (`tests/test_virtio_gpu_linux.sh`, KVM), and on WHP Ubuntu 24.04 live to
  its desktop on virtio_gpu with the pointer working (pointer to screen
  median 12 ms vs 24 with std-VGA). Windows' viogpudo never run. Linux
  makes even its cursor buffer B8G8R8X8 and puts alpha in the X byte:
  the cursor takes the fourth byte as alpha whatever the format.
  **Window resizing (2026-12-18, branch feature/display-resize):** both
  windows are resizable; after the user's resize the picture is scaled
  with bars (`display_view()` in dev_display.h, the tablet maps through
  it) and the guest is asked for the window's size 300 ms later
  (`vgpu_request_size()`: VIRTIO_GPU_EVENT_DISPLAY + config interrupt);
  EDID offered with that one mode (GNOME/Xorg picked 1920x1080 for sizes
  also in Linux's no-EDID list); cursor drawn at the host pointer
  (`vgpu_host_pointer()`); control port `resize W H`. Ran on KVM
  (`tests/test_virtio_gpu_resize_linux.sh`) and on WHP with Ubuntu 24.04
  live through `resize` (7 sizes, each followed in under a second). The
  Windows window's resize, letterbox and pointer code: compiled only.
- SMBIOS (`src/dev/dev_smbios.c`, 2026-12-17): types 0 (built-in BIOS only;
  OVMF adds its own), 1 (`-uuid U`; default all zeros, as QEMU), 3, 4 (one
  package, -smp cores), 16/17/19 (memory), 32, 127; through fw_cfg for
  OVMF, F-segment entry points (3.0 and 2.1) otherwise. Unit test plus
  dmidecode's own decoder (`tests/test_smbios.sh`); Linux on KVM reads it
  (direct boot and OVMF). On WHP (2026-12-17) Windows 11 reads it:
  Win32_PhysicalMemory "DIMM 0" 4 GB (-m 4096), vendor VirtualSlop,
  product "vslop PC", SMBIOS 3.0, socket "CPU 0" with 2 cores.
- Background VMs (2026-12-18, feature/background-vms): ACPI power button
  (`src/dev/dev_pm.c`; FADT fixed button, PM1 PWRBTN_STS/EN + SCI) and the
  control port's `shutdown [SECONDS]` (forced off after SECONDS):
  `tests/test_power_button.sh` on KVM; on WHP Windows 11 at the lock screen
  shuts down cleanly (6-7 s), Ubuntu 24.04 live reaches its shutdown and
  then waits for "remove the medium", so the timeout switched it off.
  Windows only, **never run on Windows**: `-display none`, `-attach NAME`
  (screen in named shared memory + input pipe, owner/Administrators DACL;
  `src/attach.h` protocol, `src/attach_win.h`), `-service NAME`
  (`src/service_win.h`, `service.log`), and in vslop-manager: Open screen
  (`src/attach_view_win.h`), Shut down, Install/Remove service
  (`src/manager_service_win.h`, elevated `--service-install DIR SID` /
  `--service-remove DIR`, `--dry-run FILE`), Settings for display, UUID
  (Generate) and the guest tools disc. Tested: `tests/test_attach.sh`
  (protocol threads with ASan/UBSan; the Windows producer + viewer under
  Wine, `tests/test_attach_win.c`), manager unit tests and `--selftest`
  under Wine (dialogs, service plan; Wine cannot run services).
  Owner's morning test steps: README "Background VMs". The host's
  vslop_mgr.py needs the new copy for `-display`/`-attach`.
- Closing the window (2026-12-18, feature/close-dialog; owner's request):
  the X (WM_SYSCOMMAND SC_CLOSE only) asks - Keep running in the
  background / Shut down the guest (ACPI power button, window stays,
  title says so) / Turn off now / Cancel - through TaskDialogIndirect
  (comctl32 6, now in `src/vslop.manifest`; MessageBox fallback).
  Background hides the window (not destroyed: the manager's WM_CLOSE and
  the message loop keep working) and adds a notification-area icon (click:
  show; menu: show, shut down, turn off); vslop's own console (started
  from Explorer) hides with it; with no icon and no `-attach` the window
  stays. `-close ask|background|shutdown|poweroff` (`close =` in
  -config, manager Settings "Closing the window", vslop_mgr.py). A plain
  WM_CLOSE (manager's Stop, taskkill) still turns off without asking.
  Linux SDL window: no dialog (modal on the vCPU thread); first X = power
  button, second = off; `-close background` refused there. Code:
  `src/ui_close.h` (policy, platform-free), `src/close_win.h` (dialog,
  icon). Tested: `tests/test_close.sh` (unit + `test_close_win.c` under
  Wine: task dialog clicked by its callback, tray icon, fallback, WM_CLOSE),
  SDL two-step in `tests/test_display.c` (dummy driver), manager
  --selftest. **Never run on Windows** (dialog, icon, console hiding).
- Guest agent (`-agent`, 2026-12-18, branch feature/guest-agent): clipboard
  (text) both ways and file transfer; design in docs/GUEST_AGENT.md.
  virtio-serial (virtio-console MULTIPORT, 00:06.0, 1AF4:1043, port 1
  "org.virtualslop.agent.0") in `src/dev/dev_virtio_serial.c`; protocol in
  `src/ctl/agent_proto.c` (shared with the guest program); host side in
  `src/ctl/agent.c` (files into `-agent-dir` through `hfs_*`); windows:
  clipboard listener + WM_DROPFILES + "Open received files" (vslop.c),
  SDL_CLIPBOARDUPDATE/SDL_DROPFILE (ui_sdl.h); control port `agent`,
  `clipboard [set]`, `drop NAME`; snapshot section VSR0 (refused mid-
  transfer). Guest program `tools/guest-agent/vslop-agent.c` (Windows +
  Linux), on the guest tools disc with virtio-win's vioserial
  (install.ps1 -NoAgent to skip; linux/install.sh). On by default with
  `-guest-tools`. Tested: `tests/test_agent.sh`, fuzz target `agent`,
  `tests/test_agent_linux.sh` on KVM (clipboard and files both ways,
  snapshot refused mid-transfer and the session after a load). WHP
  (2026-12-18): Linux's virtio_console with hand-made messages, and the
  Windows agent in Windows 11 started from SAC: files both ways (3 MB,
  MD5 equal), guest -> host clipboard. Not tried: host -> guest clipboard
  in a desktop session, the windows' clipboard and drops by hand,
  install.ps1 (the host's images folder still has the old disc; the new
  one is on the share as vslop-tools-agent.iso), the host's vslop_mgr.py
  does not know `-agent*` until reinstalled (use `-guest-tools`).
- Build hardening and releases (2026-12-18, WP-D, branch wp-d-build):
  Makefile `HARDEN_*` flags (Linux: canaries, FORTIFY 3 or 2, PIE, full
  RELRO, noexecstack, -fcf-protection, stack-clash; MinGW: canaries with
  static libssp, dynamicbase/nxcompat/high-entropy-va, image base above
  4 GB; `HARDEN=0` off), build.bat (MSVC `/sdl /GS /guard:cf`, link
  `/guard:cf /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /CETCOMPAT`; MinGW as
  the Makefile). `tools/check_hardening.py` (ELF via readelf, PE parsed
  in Python incl. CFG/CET/cookie) and `tests/test_hardening.sh` (in
  `make test`). `make bench` and Linux boot times: no measurable change.
  Version: `src/version.h` (0.1.0) + `git describe`; `-version`, help,
  window titles, manager title (`--selftest` checks it). CHANGELOG.md,
  docs/RELEASING.md, docs/REVIEW_POLICY.md, .github/CODEOWNERS.
  `tools/fetch_sdl2.sh` pinned (version + SHA-256). On WHP (manager,
  2026-12-18): the hardened MinGW vslop.exe boots Linux `-kernel -smp 2`
  to a shell (2 CPUs). **Not compiled:** the MSVC flags (`/sdl` turns
  some warnings into errors; CI will tell).
- Crashed state (2026-12-19, WP-G, branch wp-g-exits; SEC-009): what
  the guest or a failing hypervisor call can cause during the run no
  longer ends vslop. `crash()` in each platform file (unknown exits, KVM
  internal errors/failed entries, WHP emulator failures incl. string I/O,
  exit 5 outside gdb, failed run calls, register/interrupt calls while
  running: `KRUN()` on KVM, `CHECK()` on WHP; `KCHECK()`/`CHECK_SETUP()`
  for vm_create() still die) records the first reason
  (`src/core/vm_crash.c`) and every CPU parks (`ctl_held()` in
  control.c). Control port: `stat` "crashed: REASON", regs/read/text/
  screen/snapshot save work, resume/snapshot load refused, `reset` (or
  F11) makes a fresh VM (`machine_reset()` clears it), `poweroff` exits
  nonzero (Windows 1, Linux 2). Window titles say CRASHED. `-on-crash
  stop|exit` (config `on-crash`, vslop_mgr.py): default stop with
  -control/window/-attach/-service, else exit (batch runs keep the old
  behaviour). `debug crashtest` / `VSLOP_DEBUG=crashtest` simulates an
  unhandled exit; `tests/crash_mmio.S` (PCMPESTRI on the I/O APIC page)
  makes KVM's and WHP's emulators fail for real. Tested:
  `tests/test_control.c` test_crashed, `tests/test_crash_linux.sh` (KVM,
  in `make test`). **On WHP (2026-12-19, manager, MinGW build):** the
  real emulator failure (bootdemo + gdb writing crash_mmio into RAM:
  "Could not emulate the access to guest address 0xFEC00000"), and
  crashtest on CPU 0 and CPU 1 (Linux -kernel -smp 2): process stays,
  stat/regs/read/text/screen work, resume refused, reset recovers (Linux
  back to a shell with 2 CPUs; bootdemo reruns), poweroff after a crash
  exit 1, after a recovery exit 0. Not run on WHP: the window title,
  -attach, snapshot save while crashed (D: space), `-on-crash` itself
  (the host's vslop_mgr.py does not know it until reinstalled).
- virtio-input and the secure profile (2026-12-19, branch
  feature/virtio-input; owner approved, docs/ROADMAP.md Stage S.5):
  `-virtio-input` adds a virtio keyboard (00:10.0) and tablet (00:11.0),
  1AF4:1052 (`src/dev/dev_virtio_input.c`; config select/subsel,
  ABS 0-32767 like the USB tablet, status queue ignored, snapshot
  section VIN0). Host input (both windows, control port, `-attach`,
  `-keys` \U/\p, kbd_push()) goes through `src/core/input.c`: virtio
  while its driver runs (DRIVER_OK + event buffers posted), else USB,
  else PS/2. `-profile secure` (`src/core/profile.c`): needs `-bios`;
  virtio-gpu + virtio-input + virtio-net (restrict=internet, no host);
  no IDE function/ports (`g_ide` in dev_pci.c), e1000e, xHCI; AHCI only
  for -cdrom/-guest-tools; refuses -usb/-ide/-fda/-vga std/-nested/
  -noapic/,host/model=e1000e/rw -share/non-loopback -control and -serial;
  agent only with -agent, file transfer only with -agent-files. `-hda`
  goes on virtio-blk (`g_hd_bus = HD_BUS_VIRTIO`; any other `-hd-bus`
  refused; KVM: the guest sees 1AF4:1042 and no AHCI). Manager preset
  "Linux, secure profile (virtio only)" (`profile = secure` in vm.cfg; a
  new 32 GB disk as the other presets). Guest tools disc: vioinput (+ viohidkmdf) from the pinned
  virtio-win 0.1.302, `install.ps1 -NoInput`. Tested:
  `tests/test_virtio_input.sh` (ASan+UBSan, incl. the profile's checks
  and PCI functions), fuzz target `virtio_input`, KVM
  `tests/test_virtio_input_linux.sh` (Alpine virtio_input + evdev:
  keys, text, arrows, pointer, click, wheel from the control port; then
  `-profile secure` with OVMF + `-kernel`: the same, PCI bus only
  8086:1237/7000/7113 and 1AF4:1050/1041/1052x2). Input delivery on KVM
  waits for the vCPU loop's next poll (kick() is a no-op there), as USB.
- Process sandbox (`-sandbox on|off`, default on, 2026-12-19, WP-H;
  SECURITY.md "The process sandbox"): `src/core/sandbox.c` (option, paths
  from the options, status), `src/host/sandbox_posix.c` (no_new_privs,
  Landlock - rule set made before the first thread, `host_thread()` makes
  early threads enter it -, seccomp-bpf allow-list; SIGSYS handler names
  the call, exit 159; `VSLOP_DEBUG=sandbox` logs and lets it through,
  `VSLOP_SANDBOX_LOG=FILE` collects those lines), `src/host/sandbox_win.c`
  (job object, six mitigation policies, privileges removed). A call
  missing from the allow-list ends vslop: run the failing test with
  `VSLOP_DEBUG=sandbox` and add it. `VSLOP_DEBUG=escapetest` / control
  `debug escapetest` tries an escape. `stat` has a "sandbox:" line. SDL
  window: no_new_privs only. Tested: `tests/test_sandbox.sh` (unit, Wine,
  KVM guest + probe) and the whole suite with it on; on WHP through the
  manager: Linux -kernel -smp 2 (reset, poweroff) and Ubuntu 24.04 live
  through OVMF to its desktop in a window, probe refused (errors 367,
  1655). Not run on WHP: -service, -attach, the close dialog/tray icon,
  "Open received files", Windows guests.
- Not written: HD Audio.

Linux guests that load kernel modules crash intermittently on this
development machine because of nested KVM under VirtualBox (QUESTIONS.md
11), so module-heavy Linux tests run in CI (`tests/test_iso_boot.sh`).

Roadmap position: current focus (owner, 2026-12-15) is the path to Windows
11, seven steps at the top of docs/ROADMAP.md; steps 1-5 (memory-mapped I/O,
APIC, several CPUs, UEFI/ACPI, AHCI/display/USB/network) are done on KVM and
run on Windows with Ubuntu (2026-12-16). Step 6 is reached and the TPM half
of step 7 works: Windows 11 setup runs and passes its check with `-tpm`.
Windows 11 installs and runs (2026-12-17). Next: run this development VM
inside vslop and test from there (the stable instance + instance manager),
then SMBIOS, Secure Boot and upload speed (exits per packet); the freeze
after repeated network tests is fixed (owner, 2026-12-17). The owner tests on Windows in batches. Stage 1 (DOS) is set aside but was
tested on WHP by the bench (2026-12-17): DOS installs to and boots from a hard
disk; Alt/Ctrl combinations (BIOS shift flags, fixed by the feature agent)
and a mouse click work, re-tested 2026-12-17 13:09: Stage 1 done.

## Files
### Where things are (module map; one `.c` + `.h` per module)
Parallel agents: find your module here, change its `.c`, and its `.h`
only if another module needs the new interface. docs/CODING.md 1.3b
lists what adding a device touches.

| Folder | Modules |
|---|---|
| `src/core/` | `vm_crash` (the "crashed" state, `-on-crash`), `base` (helpers, RAM globals, `VSLOP_DEBUG` switches, platform contract `host_*`/`hv_*`), `guest_mem` (the only guest-physical -> host pointer code; ring-field accessors `gpa_ld16`/`gm_ld32`), `bus` (port + MMIO ranges), `machine` (device registration `legacy_devices_register()`, `machine_reset()`, BIOS dispatch, `machine_poll()`), `linux_boot` (`-kernel`), `kbd_layout` (`-kbd`, typing text, `i8042_register()`), `input` (where host keys and the pointer go: virtio-input, USB or PS/2), `profile` (`-profile secure`, `-virtio-input`), `term_filter`, `vslop_config` (`-config`), `snap_fmt` + `vslop_snap` + `vslop_snap_dev` (snapshot format, CPU section, save/load driver), `fd_budget` (host descriptors shared by virtio-fs and the NAT), `cpu_topo.h`/`cpu_pmu.h`/`cpu_nested.h` (CPUID/MSR policy, header-only), `vslop_core.h` (includes every interface) |
| `src/bios/` | built-in BIOS: `regs` (real-mode registers, interrupt injection), `bios_video` (INT 10h, CRTC), `bios_kbd` (INT 09h/16h), `bios_mouse`, `bios_disk` (drives, INT 13h, El Torito), `bios_boot`, `bios_fast.S` |
| `src/dev/` | one device each: `pic_pit` (PIC, PIT, port 61h), `cmos`, `i8042`, `uart` (COM1), `dev_pci`, `dev_ata`, `dev_ahci`, `dev_pm`, `dev_ioapic`, `dev_acpi`, `dev_smbios`, `dev_fwcfg`, `dev_fw` + `dev_pflash` (`-bios`, `-bios-vars`), `dev_vga`, `dev_display` (pixels for every display), `dev_e1000e`, `dev_virtio` (transport) + `dev_virtio_net` / `dev_virtio_blk` (`-hd-bus virtio`) / `dev_virtio_gpu` / `dev_virtiofs` / `dev_virtio_serial` / `dev_virtio_input`, `dev_xhci` + `usb_hid`, `dev_tpm` (+ `tpm_ppi.asl`) |
| `src/net/` | `net_user` (the NAT behind either card), `net_nohost` |
| `src/disk/` | `disk_vdi`, `disk_vbox` (VirtualBox images and `.vbox`), `disk_guard` (write failures -> pause, `-werror`, `-disk-reserve`, `-compact`) |
| `src/ctl/` | `control` (control port), `gdbstub`, `serial_tcp`, `agent` + `agent_proto` (guest agent, `-agent`) |
| `src/host/` | host contract per OS: `host_posix.c`/`host_win.c` (sockets, threads, random), `host_fs_posix.c`/`host_fs_win.c` (`-share`'s file system) |
| `src/` | `plat.h` (lock, atomics, types the platform provides), `vslop.c` (Windows/WHP), `vslop_kvm.c` (Linux/KVM), Windows-only UI headers (`attach*.h`, `service_win.h`, `close_win.h`), `ui_sdl.h`, `ui_close.h` (`-close`), the manager (`manager_*`) |

Builds: the Makefile and `build.bat` compile every `.c` under `src/core`,
`bios`, `dev`, `net`, `disk`, `ctl` separately (objects in `build/obj/`);
test scripts get the same lists from `tests/srcs.sh`.

- `src/core/vslop_core.h` - every machine module's header in one include
  (platform files, tests). The modules: `src/core/` (base: helpers, RAM
  globals, debug switches and the platform contract; bus; machine: BIOS
  dispatch, device registration, reset; linux_boot; kbd_layout; snapshot),
  `src/bios/` (the built-in BIOS), `src/dev/` (one file per device),
  `src/net/`, `src/disk/`, `src/ctl/`; `src/plat.h` the lock and types
  the platform provides; `src/host/` the host contract per platform. New
  hardware is a new module: docs/CODING.md 1.3b
- `src/vslop.c` - Windows platform layer (WHP, window, console), the real
  target
- `src/vslop_kvm.c` - Linux platform layer (KVM, terminal). Interactive, or
  scripted with `-keys`/`-expect`; `-trace` logs every BIOS call
- `src/bios/bios_fast.S` - source of the BIOS calls answered inside the guest with
  no VM exit; its assembled bytes are embedded in `src/core/machine.c` as
  `BIOS_FAST[]`. `-nofast` turns it off
- `tests/bootdemo.img` - 1.44 MB floppy with a tiny test boot sector;
  `tools/make_bootdemo.py` regenerates it
- `tests/test_bootdemo.sh` - boots it under KVM, or under the software
  emulator when there is no `/dev/kvm`
- `tests/test_bios_fast.sh` (+ `bios_fast_test.S`) - checks the embedded
  fast-path bytes match the source and runs them on a real-mode CPU under QEMU
- `tests/test_linux_boot.sh` - boots a real Linux kernel to a shell (needs
  `/dev/kvm` and a static busybox; downloads Alpine's kernel into `build/`
  once); `tests/make_initrd.py` builds its initramfs
- `tests/test_iso_boot.sh` - boots Alpine's ISO through the BIOS to a login
  and a shell (CI only, see above; downloads 64 MB into `build/`)
- `src/dev/dev_pci.c`, `src/dev/dev_ata.c` - PCI configuration space and the IDE
  controller
- `tests/test_pic_pit.py`, `test_cmos.py`, `test_i8042.py`, `test_uart.py` -
  Python models of device logic. They check the design is self-consistent;
  they do not run the C code
- `src/dev/dev_display.c` - the screen as pixels for every display (text,
  mode 13h, framebuffer) and screenshots; `src/dev/font_vga16.h` its font,
  generated by `tools/make_font.py` (do not edit by hand)
- `src/ui_sdl.h` - the Linux build's SDL2 window (`-display sdl`), included
  by `vslop_kvm.c` when built with `HAVE_SDL2`; `tests/test_display.sh` +
  `tests/test_display.c` test both without a hypervisor
- `src/disk/disk_guard.c` - what happens when the host refuses a disk
  write (hold + pause + retry), the free-space floor, `-compact`;
  `tests/test_disk_guard.sh` (+ `.c`; `tests/stub_host_disk.h` is the
  disk part of the host contract for test stubs),
  `tests/test_disk_safety_linux.sh` (TRIM and a full drive with a real
  guest on KVM)
- `src/ui_close.h` - `-close` (what the window's X does), shared;
  `src/close_win.h` - the Windows close dialog and notification-area icon;
  `tests/test_close.sh` (+ `test_close.c`, `test_close_win.c` under Wine)
- `src/disk/disk_vdi.c`, `src/disk/disk_vbox.c` - VirtualBox `.vdi` images and
  snapshot chains, and the `.vbox` machine file reader; `tests/test_vdi.sh`
  (against qemu-img) and `tests/test_vdi_chain.sh` (+ `test_vdi_chain.py`,
  which writes VMs with snapshots and reads them with its own reader)
- `src/core/guest_mem.h` - the only code that turns guest-physical addresses
  into host pointers (`gpa_ptr`, `gpa_read`, `gpa_fixed`, checked `rd8`...).
  Never write `ram + x` or `ram[x]` elsewhere; `tests/test_guest_mem.sh`
  (in `make test`) fails if you do
- `src/dev/dev_tpm.c` - TPM 2.0 (CRB interface over libtpms); `tests/test_tpm.sh`
  + `tests/test_tpm.c` drive it like a guest driver with no hypervisor
- `src/ctl/control.c` - the control port (`-control`): protocol, session, CPU 0
  requests and pause; platform contract at its top, implemented by
  `src/host/host_posix.c` / `src/host/host_win.c` (listening sockets, thread, random)
  and `ctl_plat_*()` in each platform file. `src/ctl/serial_tcp.c` - COM1 on a
  TCP port (`-serial tcp:`)
- `tests/test_control.sh` (+ `.c`) - the control protocol and serial
  back-pressure on the machine model, no hypervisor; `tests/control_stub.h`
  is its stub platform, shared with `tests/fuzz/fuzz_control.c` and
  `tests/test_control_net.c`; `tests/test_control_net.sh` - real sockets
  end to end with `tools/vslop_ctl.py` (`CONTROL_WINE=1`: the Windows build
  under Wine too)
- `src/ctl/gdbstub.c` (+ `.h`) - the GDB remote stub, used by
  `control.c`; platform contract (`gdb_plat_get/set/debug/caps`) at its
  top. `tests/test_gdb.sh` (+ `test_gdb.c`, `test_gdb_net.c`) tests it,
  `tests/fuzz/fuzz_gdb.c` fuzzes it
- `src/core/cpu_nested.h` - `-nested`: CPUID VMX/SVM filter and VMX/SVM MSR
  names, shared by both platform files; `tests/test_nested.sh` (+ `.c`);
  `tools/nested_check.sh` runs inside a guest
- `src/net/net_nohost.c` - `-net user,nohost`; `tests/test_nohost.sh` (+ `.c`)
- `tools/vslop_mgr.py` - host-side instance manager (start/stop vslop
  builds for a client in a guest); `tools/vslop_mgrctl.py` its client;
  `tests/test_mgr.sh` (+ `test_mgr.py`, `mgr_fake_vslop.py`)
- `src/core/vslop_config.c` - `-config FILE` (lexer shared with the manager);
  `tests/test_config.sh` (+ `.c`)
- `src/manager_win.c`, `src/manager_core.h`, `src/manager.rc`,
  `src/manager_res.h`, `src/manager.manifest` - `vslop-manager.exe`, the VM
  manager window (Windows); `tests/test_manager.sh` (+ `test_manager.c`,
  `test_mgr_child.c`; `--selftest` under Wine)
- `src/dev/dev_virtio.c` - virtio over PCI (transport for virtio devices);
  `src/dev/dev_virtiofs.c` - shared folders (virtio-fs + FUSE server, `-share`),
  host side in `src/host/host_fs_posix.c` / `src/host/host_fs_win.c` (linked into
  both programs and the test stubs: `HOST_FS_*` in `tests/srcs.sh`); `tests/test_virtiofs.sh` (+ `.c`),
  `tests/test_virtiofs_linux.sh` (real Linux driver, needs /dev/kvm),
  `tests/fuzz/fuzz_virtiofs.c`; `src/dev/dev_virtio_gpu.c` - the virtio GPU
  (`-vga virtio`), `tests/test_virtio_gpu.sh` (+ `.c`),
  `tests/test_virtio_gpu_linux.sh`, `tests/fuzz/fuzz_virtio_gpu.c`
- `tools/vslop_serial.py` - waits on a guest's `-serial tcp:` line instead
  of sleeping (presets for Windows SAC and Linux; `vslop_mgrctl.py ...
  serial NAME` for manager instances); `tests/test_serial_wait.sh` (+ `.py`)
- `tools/vslop_ctl.py` - the control port's client (Python 3, standard
  library only); `screen FILE.png` saves the display; `gdb-proxy PORT` /
  `gdb-stdio` connect stock gdb to the GDB stub
- `tools/fetch_libtpms.sh` - libtpms built from pinned upstream source into
  `build/third_party/libtpms` (what `make` links); `tools/build_mingw_tpm.sh`
  - OpenSSL + libtpms + TRE cross-compiled for `vslop.exe` into
  `build/third_party/mingw`; versions and hashes in `tools/third_party.lock`
- `tools/vslop_emu.py` - pure-software interpreter for the boot sector, for
  machines with no hypervisor at all; also renders the site's screenshot
  (`--png`)
- `bench/` - source of `vslbench.img`, the benchmark floppy; results and
  method in `bench/README.md`, screenshots in `bench/results/`
- `tests/test_e1000e.sh` (+ `.c`) - the e1000e's TCP segmentation driven
  through its transmit ring, no hypervisor
- `tests/bench_net.c` - network throughput benchmark (`make bench`): the
  e1000e and NAT driven by a simulated guest over loopback sockets; reports
  MB/s, vslop time, exits, interrupts, frames and syscalls per MB
- `tests/test_net_thread.c` (+ `.sh`) - the NAT's sender thread under load:
  several "vCPU" threads, real sockets, resets, full sockets, a small
  buffer budget; every byte checked; plain, ASan+UBSan and TSan builds
- `Makefile` - Linux-side build, `make test` and `make test-changed`
- `tools/test_changed.py` - `make test-changed`: picks the tests covering
  the changed files (docs/CODING.md 7.4a); `tests/test_select.sh` tests it
- `build.bat` - MSVC (`cl`) or MinGW build on Windows
- `docs/ARCHITECTURE.md`, `docs/ROADMAP.md`, `docs/QUESTIONS.md`,
  `docs/WHP_VERIFY.md` - design, plan, open questions, settled WHP API checks
- `docs/CODING.md` - coding guidelines (target direction) and the
  refactor backlog
- `docs/AGENT_HANDOFF.md` - how the feature agent and the test-bench agent
  share the repository (pushes, "Test on the bench:" notes, bench results)
- `docs/BENCH_REPORTS.md` - the test-bench agent's reports on each push;
  open items for the feature agent at its top
- `docs/*.html`, `docs/assets/`, `docs/status.js` - the project website for
  GitHub Pages. Every status shown there comes from `docs/status.js`; edit
  that one file when the state changes. Published with GitHub Pages from
  `docs/` on `bootstrap`: https://c0nfund0.github.io/VirtualSlop/
- `.github/workflows/` - `linux-tests.yml`, `windows-build.yml`, `fuzz.yml`,
  `whp-bench.yml` (self-hosted, off until set up); docs/CI_RUNNER.md.
  `tests/test_fuzz_repro.sh` (+ `tests/fuzz/standalone_main.c`): every
  fuzz target on its reproducers and seeds with gcc + ASan/UBSan, in
  `make test`; `tests/whp_smoke.py` the WHP runner's boot check
- `src/core/vslop_snap.c` - machine snapshots (`snapshot save/load` on the
  control port, Stage V): format, CPU state, Stage 2 devices;
  `src/core/vslop_snap_dev.c` - the later devices' sections and save-time
  refusals. `tests/test_snapshot.c` (+ `.sh`) round-trips it in memory,
  no hypervisor; `tests/test_snapshot_linux.sh` (+ `.py`, needs /dev/kvm;
  the `.py` also drives a manager instance on WHP) on a live Linux guest;
  fuzz target `snapshot` (`tests/fuzz/fuzz_snapshot.c`)
- `tools/make_guest_tools.py` - builds `build/vslop-tools.iso`, the guest
  tools disc for `-guest-tools`, from the pinned, hash-checked downloads in
  `tools/guest-tools.lock`; the disc's own scripts and READMEs are in
  `tools/guest-tools/` (`windows/install.ps1` checks signatures before
  installing). `--check-updates` only reports. `tests/test_guest_tools.sh`
  checks the second CD drive on AHCI and IDE
- `src/dev/tpm_ppi.asl` - the TPM's PPI/memory-clear `_DSM` (SSDT source);
  `src/dev/tpm_ppi_aml.h` is generated from it by `tools/make_tpm_ppi.py`
  (needs ACPICA's iasl; do not edit by hand); `tests/test_tpm_ppi.sh`
  (+ `tpm_ppi_test.asl`), `tests/test_tpm_ppi_linux.sh` (+ `.py`)
- `src/dev/dev_virtio_input.c` - virtio-input (`-virtio-input`);
  `src/core/input.c` routes host input to it, USB or PS/2;
  `src/core/profile.c` - `-profile secure`; `tests/test_virtio_input.sh`
  (+ `.c`), `tests/fuzz/fuzz_virtio_input.c`,
  `tests/test_virtio_input_linux.sh` (+ `tests/vin_evtest.c`, a static
  evtest for the guest's initramfs)
- `src/dev/dev_virtio_blk.c` - virtio-blk (`-hd-bus virtio`); `tests/test_virtio_blk.sh`
  (+ `.c`), `tests/fuzz/fuzz_virtio_blk.c`, `tests/test_virtio_blk_linux.sh`
  (KVM: Alpine, OVMF, full drive, VDI, AHCI comparison)
- `src/dev/dev_virtio_net.c` - virtio-net (`-net user,model=virtio`);
  `tests/test_virtio_net.sh` (+ `.c`), `tests/fuzz/fuzz_virtio_net.c`;
  `tests/test_net.sh` with `NET_MODEL=virtio`; `build/bench_net -virtio`
- `src/dev/fseg_layout.h` - where the built-in BIOS's tables sit in the F
  segment (header-only); `tests/test_fw_tables.sh` (+ `.c`)
- `src/dev/dev_smbios.c` - SMBIOS tables (`-uuid`); `tests/test_smbios.sh`
  (+ `test_smbios.c`; dmidecode decodes the dumps; Linux guest on KVM)
- `src/core/term_filter.c` - what a guest may write to the host terminal (COM1
  on the terminal, port E9h; SEC-010); `tests/test_term_filter.sh` (+ `.c`)
- `src/version.h` - the version number (docs/RELEASING.md, CHANGELOG.md);
  `tools/check_hardening.py` + `tests/test_hardening.sh` - the build
  hardening check; docs/REVIEW_POLICY.md + `.github/CODEOWNERS` - review
  of guest-facing code
- `src/dev/dev_fw.c` - external firmware (`-bios`) loading and its persistent
  variable store (`-bios-vars`, for Secure Boot, Stage 4b). `src/dev/dev_pflash.c` - the
  store's flash chip (pure state machine). `tests/test_fw_vars.sh`
  (+ `test_fw_vars.c`) with real file I/O, no hypervisor;
  `tests/test_uefi_flash.sh` real OVMF on KVM incl. Secure Boot;
  `tests/fuzz/fuzz_pflash.c`; `tools/build_ovmf.sh` builds OVMF (owner)

## Build and run
Windows:

    build.bat                                   (vslop.exe and vslop-manager.exe)
    build\vslop-manager.exe                     (the VM manager window)
    build\vslop -config "%USERPROFILE%\vslop VMs\My VM\vm.cfg"
    build\vslop -fda build\bootdemo.img
    build\vslop -create disk.img 512
    build\vslop -hda disk.img -cdrom freedos.iso -boot dc
    build\vslop -kernel bzImage -initrd initrd.gz

Linux:

    make                                               # everything into build/, vslop.exe too if MinGW-w64 is installed
    build/vslop -fda tests/bootdemo.img                # interactive, Ctrl-] quits
    build/vslop -fda tests/bootdemo.img -keys 'hi\e' -expect 'vslop test OK'
    build/vslop -fda freedos.img -keys 'dir\r' -timeout 60 -settle 2500 -trace 2>bios.log
    build/vslop -kernel build/test-vmlinuz -initrd build/test-initrd.gz
    make test                                          # all checks; each skips if what it needs is missing
    python3 tools/vslop_emu.py tests/bootdemo.img      # no hypervisor needed; boot sector only

## Git setup
Remote `origin` is the public GitHub repository (public since 2026-12-15) `c0nfund0/VirtualSlop`. The
working branch is `bootstrap`, not `main`/`master`: this environment's push
tooling refuses those. Commit and push only when the owner asks. There is also
an orphaned, empty repo named `vmmin` under the same account, left over from
an earlier name; harmless, and only the owner can delete it.

The older single-page status site (`Dockerfile` + `web/`) was removed on
2026-12-15; `docs/` replaces it.
