# AGENTS.md - read this first

## Goal
`vmmin`: a minimal virtualization program for modern Windows, built on the Windows
Hypervisor Platform (WHP). Start with a bare-minimum core. Everything else is an
optional module added later. Ultimate goal: boot modern Windows and Linux guests.

## Current state
- `vmmin.c` (single file, C) is a **first draft that has never been compiled or run
  on Windows.** It was written in a Linux sandbox and only syntax-checked against a
  stand-in header. Assume there are compile errors (WHP names were written from
  memory; check `WinHvPlatformDefs.h`) and runtime bugs.
- Target first milestone: `vmmin -fda bootdemo.img` prints "vmmin test OK" and echoes
  typed keys. Then boot FreeDOS (floppy, hard disk, ISO).
- A static review pass (from this same sandbox, still no Windows machine involved)
  found one likely-wrong WHP register name (now fixed, see `WHP_VERIFY.md`) and one
  bitfield shift amount that's still unresolved and worth checking first during
  Stage 0. See `WHP_VERIFY.md` for the checklist and `QUESTIONS.md` for open
  decisions.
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
- `vmmin.c` - the VMM (Windows/WHP, the real target)
- `vmmin_kvm.c` - headless Linux/KVM test harness for the BIOS call logic only
  (no window, disks, VGA mode 13h, or mouse); see the file header for scope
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
- `Dockerfile` + `web/index.html` - a static status/roadmap page (not part of
  vmmin itself), deployed separately for human reading; regenerate `web/index.html`
  by hand when the state it describes changes, it isn't built from the .md files
- `.github/workflows/linux-tests.yml` - CI for the Linux-side tooling only
- `.github/workflows/windows-build.yml` - CI that compiles vmmin.c with MSVC
  (compile-only, can't run it; see "Build and run" below)
- `build.bat` - MSVC (`cl`) or MinGW build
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
    build.bat
    vmmin -fda bootdemo.img
    vmmin -create disk.img 512
    vmmin -hda disk.img -cdrom freedos.iso -boot dc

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
`vmmin_kvm.c` is a separate, much smaller program that exercises only the
BIOS call plumbing (INT 10h teletype, INT 16h keyboard, the out-0xE0
trampoline, boot-sector loading) on Linux via KVM, so changes to that logic
can be sanity-checked without a Windows machine. It is not a substitute for
rule 1 above: passing here does not mean `vmmin.c` works on WHP, only that
the shared BIOS semantics are plausible.

    gcc -O2 -Wall -o vmmin_kvm vmmin_kvm.c
    ./vmmin_kvm bootdemo.img                    # expects "vmmin test OK", exit 0
    ./vmmin_kvm bootdemo.img --keys "hi\x1b"     # custom scripted keys

Requires `/dev/kvm` (kvm group membership or root, CPU with VT-x/AMD-V
exposed to the process - nested virtualization if run inside a VM already).

When even that isn't available (e.g. this sandbox: no `/dev/kvm`, no VT-x/AMD-V
exposed to it at all), `vmmin_emu.py` does the same test by decoding the boot
sector's instructions in plain Python - no hardware virtualization needed,
works anywhere Python 3 does:

    python3 vmmin_emu.py bootdemo.img
    python3 vmmin_emu.py bootdemo.img --png out.png   # also renders a screenshot (needs Pillow)

`./test.sh` picks whichever of the two is available automatically. CI
(`.github/workflows/linux-tests.yml`) runs the compile + the software-emulator
test on every push; the KVM test runs too if the runner happens to expose
`/dev/kvm`, but doesn't fail the job if it doesn't.
