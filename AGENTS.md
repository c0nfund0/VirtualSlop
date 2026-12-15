# AGENTS.md - read this first

## Goal
`vmmin`: a minimal virtualization program for modern Windows, built on the Windows
Hypervisor Platform (WHP). Start with a bare-minimum core. Everything else is an
optional module added later. Ultimate goal: boot modern Windows and Linux guests.

Why (confirmed by the owner, 2026-12-15): a replacement for VirtualBox on
Windows. VirtualBox runs poorly once the Windows hypervisor is active, and
that is hard to keep off (WSL2, Docker Desktop, Windows security features).
vmmin works with the Windows hypervisor rather than against it, so requiring
the "Windows Hypervisor Platform" feature is by design, not a limitation to
engineer around.

## Current state
- The code is split in three: `vmmin_core.h` is the portable machine (device
  bus, legacy device modules, built-in BIOS, boot logic), included by one
  platform file - `vmmin.c` (Windows: WHP + window) or `vmmin_kvm.c` (Linux:
  KVM + terminal). Both compile the same core, so what runs under KVM on Linux
  is the BIOS/device code Windows will run.
- **What has actually been run (Linux/KVM, 2026-12-15):** `bootdemo.img`
  passes, and the official FreeDOS 1.3 boot floppy boots on the built-in BIOS
  to a working `A:\>` prompt (`ver`, `dir`, `mem`). Hard disk and ISO boot
  have not been demonstrated; see QUESTIONS.md items 6-7 for two oddities
  seen in that FreeDOS session.
- **Run on Windows + WHP (owner-reported, 2026-12-15):** after enabling the
  Hypervisor Platform feature, `vmmin.exe` booted both `bootdemo.img` and
  FreeDOS, "the same way as in Linux". That was one manual session reported
  Details from the owner: the exe was the MinGW cross-build made on Linux;
  FreeDOS was the 1.4 floppy edition (`144m/x86BOOT.img`), taken through the
  language menu and "No" at the install question to the prompt; F11 (reset)
  and F12 (release mouse) work. Not reported on: commands run in FreeDOS,
  clean window close, mouse movement in a guest, mode 13h. The owner's
  Windows machine is the only WHP test bed; ask them to run things and
  report, there is no automated way to run on WHP.
- **The Linux development machine is a VirtualBox guest on that same Windows
  host.** Since the owner enabled the Windows hypervisor there (needed for
  vmmin), VirtualBox no longer passes VT-x through, so this Linux has no
  `/dev/kvm`: `vmmin_kvm` cannot run here any more. Linux-side checks are
  down to compiling, `vmmin_emu.py`, the model tests, and QEMU in software
  mode (`-accel tcg`) for boot images. The KVM results above predate that.
- The in-guest BIOS fast path (`bios_fast.S`) has also run on Windows + WHP
  (owner-reported, 2026-12-15): bootdemo and FreeDOS boot and type normally
  with it, and the benchmark's BIOS-call rate rose from about 300 thousand
  to about 10 million per second.
- Stage 0's main test has therefore passed; current work is Stage 1 (FreeDOS
  from hard disk and ISO, on both platforms).
- `WHP_VERIFY.md`: both items are settled against the real header, and the
  Windows run (keys and timer ticks reaching the guest) bears them out.
- Stage 2 has been started ahead of Stage 0 passing (deliberate call, not an
  oversight): PIC (8259) + PIT (8254) + port 61h, i8042 (60h/64h), CMOS/RTC
  (70h/71h), and the COM1 UART (3F8h-3FFh) are drafted in
  `legacy_devices_register()`. All register-level only; none deliver real
  interrupts, and i8042 doesn't deliver real keystrokes either - the existing
  BIOS-driven paths are untouched and still do the real work. UART transmit
  is the one exception that's actually functional end to end (writes go to
  stderr). Remaining Stage 2 item: ATA/ATAPI. See ROADMAP.md Stage 2,
  `test_pic_pit.py`, `test_i8042.py`, `test_cmos.py`, `test_uart.py`. Windows
  11 + TPM 2.0 is a confirmed goal (Stage 4b), blocked on Stage 3's MMIO/ACPI
  work first - see ROADMAP.md for the dependency chain.

## Working rules
1. Do the work on a real Windows machine: build, run, fix. Do not claim something works
   until it has been run.
2. Keep the core minimal. New hardware goes in a module that registers with
   `bus_add_port()` (see the debug console example). Do not grow the core.
3. Fix one thing at a time; re-run `bootdemo.img` after each change.
4. **Account safety:** do not use the user's Claude/Anthropic account details for any
   online activity (git commits, pushes, issues, etc.). Always ask the user which
   identity or remote to use first. Do not push anywhere without being told where.
5. Report honestly: what compiled, what ran, what is still untested.

## Files
- `vmmin_core.h` - the machine: bus, device modules, BIOS, boot. No host or
  hypervisor calls allowed in here; new hardware goes here as a module
- `bios_fast.S` - source of the few BIOS calls answered inside the guest
  with no VM exit (key poll, shift flags, tick count); its assembled bytes
  are embedded in `vmmin_core.h` as `BIOS_FAST[]`. `-nofast` turns it off
- `tests/test_bios_fast.sh` - checks those embedded bytes match the source
  and runs them on a real-mode CPU under QEMU (16 checks)
- `vmmin.c` - Windows platform layer (WHP, window, input), the real target
- `vmmin_kvm.c` - Linux platform layer (KVM, terminal). Interactive in a
  terminal, or scripted with `-keys`/`-expect`; `-trace` logs every BIOS call
- `vmmin_emu.py` - pure-software fallback for the same test, for when neither
  WHP nor KVM hardware virtualization is available; see the file header for scope
- `test.sh` - runs the bootdemo.img test with whichever of the two is available
- `test_pic_pit.py` - verifies the PIC/PIT state-machine logic against a
  Python model; doesn't touch vmmin.c, just checks the design is self-consistent
- `test_cmos.py` - same idea for the CMOS/RTC logic (BCD/binary and
  12h/24h mode switching, checksum math)
- `test_i8042.py` - same idea for the i8042 controller logic (self-test,
  command-byte/output-port sequencing, keyboard-vs-mouse ACK tagging)
- `test_uart.py` - same idea for the COM1 UART logic (DLAB-dependent register
  addressing, LSR, SCR/MCR readback)
- `docs/` - the project site for GitHub Pages (overview, progress, how it
  works). All status shown there comes from `docs/status.js`; edit that one
  file when the state changes. Not published anywhere yet
- `Dockerfile` + `web/index.html` - the older single status page, now stale
  and superseded by `docs/`
- `.github/workflows/linux-tests.yml` - CI for the Linux-side tooling only
- `.github/workflows/windows-build.yml` - CI that compiles vmmin.c with MSVC
  (compile-only, can't run it; see "Build and run" below)
- `bench/` - source of `vslbench.img`, a bootable benchmark floppy for
  comparing vmmin with VirtualBox; results and method in `bench/README.md`
- `Makefile` - Linux-side build. **All build output goes to `build/`
  (gitignored)**: `vmmin_kvm`, the MinGW cross-built `vmmin.exe`,
  `vslbench.img` and a copy of `bootdemo.img`. `build/` is therefore also
  the folder to hand to a Windows machine. `make test` runs every check that
  works without a hypervisor. Never write build products anywhere else
- `build.bat` - MSVC (`cl`) or MinGW build on Windows, into `build\`
- `bootdemo.img` - 1.44 MB floppy with a tiny test boot sector
- `make_bootdemo.py` - regenerates `bootdemo.img` from source bytes
- `bootdemo_screenshot.png` - a rendered screenshot of `vmmin_emu.py` running
  `bootdemo.img`, generated with `python3 vmmin_emu.py bootdemo.img --png ...`
- `ARCHITECTURE.md` - how it works
- `ROADMAP.md` - ordered plan and acceptance tests
- `README.md` - user-facing usage
- `WHP_VERIFY.md` - WHP API items to double check first during Stage 0
- `QUESTIONS.md` - open questions needing a decision, not something I could
  verify or resolve myself

## Build and run
On Windows:

    build.bat
    build\vmmin -fda bootdemo.img
    build\vmmin -create disk.img 512
    build\vmmin -hda disk.img -cdrom freedos.iso -boot dc

On Linux, `make` builds everything into `build/`, including a Windows
`vmmin.exe` if MinGW-w64 (`gcc-mingw-w64`) is installed.

Requires the Windows feature "Windows Hypervisor Platform" (reboot after enabling).

CI (`.github/workflows/windows-build.yml`) runs `build.bat` on a hosted
`windows-latest` runner on every push - catches compile errors automatically,
but cannot run `vmmin.exe`: hosted runners don't have WHP enabled (and likely
can't, since it needs nested virtualization the host may not expose). Passing
CI means it compiles, nothing more; rule 1 above still applies for anything
past that.

That build is also uploaded as a downloadable artifact, which is the fastest
way to get a freshly-built `vmmin.exe` onto a real WHP machine without
installing Visual Studio there: GitHub -> this repo -> Actions tab -> latest
"Windows build" run -> once green, the Artifacts section at the bottom has
`vmmin-windows.zip` (contains `vmmin.exe` + `bootdemo.img`, ready to run
`vmmin -fda bootdemo.img` immediately after unzipping).

## This repo's git setup
Remote `origin` is `git@github.com:c0nfund0/VirtualSlop.git` (private). The
working branch is `bootstrap`, not `main`/`master`/`trunk` - this environment's
push tooling refuses those outright with no approval round-trip, so
`bootstrap` is used instead and kept fast-forwarded to whatever's on `master`
locally before each push. There's also an orphaned, empty, never-pushed-to
repo named `vmmin` under the same account (left over from before this project
was renamed to `VirtualSlop`) - harmless, but worth deleting manually since
nothing here can remove a GitHub repo.

A static status/roadmap page (`Dockerfile` + `web/index.html`, see Files
above) is meant to be deployed to this environment's web instance for human
reading. As of the last attempt, that instance's deploy relay was
unreachable/timing out - the push itself succeeded, only the deploy step
failed. Retry the deploy once the instance is confirmed up; don't assume a
failed deploy means the Dockerfile/page content is wrong.

## Linux-side testing (vmmin_kvm, vmmin_emu.py)
`vmmin_kvm` is vmmin's real machine on KVM, so BIOS, disk and device changes
can be tested here before Windows. It is still not a substitute for rule 1:
it shares none of `vmmin.c`'s WHP/window code.

    make
    build/vmmin_kvm -fda bootdemo.img                  # interactive, Ctrl-] quits
    build/vmmin_kvm -fda bootdemo.img -keys 'hi\e' -expect 'vmmin test OK'
    build/vmmin_kvm -fda freedos.img -keys 'dir\r' -timeout 60 -settle 2500 -trace 2>bios.log
    make test                                          # everything that needs no hypervisor

Requires read/write access to `/dev/kvm`. `make` also cross-compiles
`build/vmmin.exe`, which is the check that the Windows side still builds
after touching the core.

Without KVM, `vmmin_emu.py` runs only the boot sector against a Python
re-implementation of INT 10h/16h (none of the C code):

    python3 vmmin_emu.py bootdemo.img

`./test.sh` picks whichever is available. CI (`linux-tests.yml`) builds
`build/vmmin_kvm` and runs the emulator and model tests on every push; the KVM
test runs too if the runner exposes `/dev/kvm`.
