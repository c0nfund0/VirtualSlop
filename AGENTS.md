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
- `build.bat` - MSVC (`cl`) or MinGW build
- `bootdemo.img` - 1.44 MB floppy with a tiny test boot sector
- `make_bootdemo.py` - regenerates `bootdemo.img` from source bytes
- `ARCHITECTURE.md` - how it works
- `ROADMAP.md` - ordered plan and acceptance tests
- `README.md` - user-facing usage

## Build and run
    build.bat
    vmmin -fda bootdemo.img
    vmmin -create disk.img 512
    vmmin -hda disk.img -cdrom freedos.iso -boot dc

Requires the Windows feature "Windows Hypervisor Platform" (reboot after enabling).

## Linux-side testing (vmmin_kvm)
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
