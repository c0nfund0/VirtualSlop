# Open questions

Things that came up while continuing the project autonomously and need your
input or a judgment call, rather than something I could resolve or verify
myself. (Earlier entries were written in a sandbox with no KVM; since
2026-12-15 the shared core does run under Linux/KVM, see AGENTS.md.)

## 1. Access to a real Windows + WHP machine (resolved 2026-12-15)

Resolved: the owner has one and ran vslop on it; bootdemo and FreeDOS boot.
Original text kept below for context.

Every roadmap stage after 0 depends on actually compiling and running
`src/vslop.c` on Windows with Hyper-V Platform enabled. I can keep doing static
review, Linux-side test tooling, and docs indefinitely, but none of it
substitutes for that first real build-and-run. Do you have access to such a
machine, and if so, is there anything useful I can prep to make that session
faster (e.g. a short compile-error-triage checklist, which I've started in
WHP_VERIFY.md)?

## 2. Resolved: yes, keep going ahead of Stage 0 passing

You confirmed continuing is fine even without Windows testing yet. Drafted
Stage 2 item 1 (PIC+PIT+port 61h) as a result - see ROADMAP.md and
`legacy_devices_register()` in vslop.c. Kept it deliberately additive (new,
unclaimed I/O ports only; `irq_vec()`/`inject()` untouched) so it can't
regress the one thing that has any test coverage right now. The real risk
of working this far ahead: every one of these modules is accumulating
without ever having been run once, so when Stage 0 finally happens there
could be a backlog of interacting bugs to untangle at once instead of one
at a time per AGENTS.md rule 3. Flagging that cost, not objecting to it -
your call stands.

## 3. Mouse callback calling convention (`int74` in vslop.c)

Flagged in ARCHITECTURE.md: `int74()` pushes the mouse packet (status/X/Y)
onto the guest stack and jumps into the registered handler, but never sets
AX/BX/CX/DX. I don't have confident, verified recall of whether the real
BIOS INT 15h/AX=C207h "set mouse handler" convention expects the packet in
registers or on the stack (and in what order) - I found conflicting
possibilities in memory and didn't want to guess at something that would fail
silently (wrong mouse data, no crash) rather than loudly. Options:
- Leave it for the Windows-side session to check against Ralf Brown's
  Interrupt List or real CTMOUSE source once real hardware is available.
- I can look it up now if you'd rather - that needs a new URL approval
  (outbound network access is gated in this sandbox) since it's outside the
  current allowlist.
Not urgent either way: `bootdemo.img` doesn't exercise the mouse at all.

## 4. CI scope (partially resolved: Windows compile check added)

Added `.github/workflows/windows-build.yml`: compiles `src/vslop.c` with MSVC on
GitHub's hosted `windows-latest` runner via `ilammy/msvc-dev-cmd` + `build.bat`
on every push. This should catch the "fix API name and type errors" class of
bugs automatically. Caveat - genuinely unverified, flagging rather than
claiming it works: I can't confirm from this sandbox that the hosted runner's
Windows SDK actually includes `WinHvPlatform.h`/`WinHvPlatform.lib` (they've
shipped in the SDK since roughly 10.0.17134.0, and hosted images track fairly
current SDKs, so I'd expect yes, but "I'd expect" isn't "I checked"). First
push will settle it one way or the other - if it fails on a missing header
instead of a code error, that's the answer.

It's compile-only and can't become more than that in hosted CI: running
`vslop.exe` needs the Hypervisor Platform feature enabled on a real machine
(AGENTS.md rule 1), which no hosted runner offers, and likely no nested-virt
self-hosted runner reliably exposes either. A self-hosted Windows runner (your
own machine, registered as a GitHub Actions runner) is the only way to get
real run-and-report CI, and it would tie up that machine whenever a workflow
fires - worth it once Stage 1+ needs repeated FreeDOS boot verification, probably
not worth the setup cost just for Stage 0.

## 5. Housekeeping: the orphaned `vslop` GitHub repo

Already mentioned once, repeating since it's still unresolved: an empty
private repo named `vslop` (from before the project was renamed to
`VirtualSlop`) still exists under c0nfund0 on GitHub. I have no delete
capability through the tools available to me - you'll need to remove it
manually if you don't want it lying around.

## 6. FreeDOS FDISK refuses to partition a vslop hard disk (open)

Under vslop on Linux/KVM with the FreeDOS 1.3 boot floppy and a blank 64 MB `-hda`
image, `fdisk /auto 1` stops with "The FLAG_SECTOR value in the fdisk.ini
file is out of range". The BIOS trace shows sane INT 13h answers (AH=08h:
130 cylinders, 16 heads, 63 sectors; AH=41h/48h/42h succeed). Not yet run
under QEMU with the same floppy, which would say whether this is vslop's BIOS
or that disk's `fdisk.ini`. Until it is resolved, hard-disk boot is
undemonstrated.

## 7. FreeDOS MEM shows 128K conventional memory (open, probably cosmetic)

QEMU with the same floppy shows 639K. Programs still get the full ~500K, and
MEM 1.12's changelog mentions a similar misreport "on some machines" fixed by
rebuilding, so this is likely a quirk of the MEM 1.11 on that floppy. What in
vslop's BIOS triggers it is unknown: changing the BDA memory word, the E820
map or the RAM size makes no difference, and MEM never calls INT 12h.

## 8. Publishing the site in `docs/`

The GitHub Pages site is built but not pushed or enabled. The repo is
private; Pages on a private repo needs a paid GitHub plan, and the published
site is public either way.

## 9. Guest clock: local time or UTC?
The CMOS clock reports the host's local time, which is what DOS and Windows
guests expect. Linux assumes UTC, so a directly booted Linux guest's clock is
off by the host's UTC offset (2 hours in the first test). Options: leave it;
make `-kernel` imply a UTC clock; add an explicit switch. Decided (owner,
2026-12-18): an explicit switch, `-rtc utc|local`, local by default; the VM
manager's Linux preset writes `rtc = utc`.

## 10. Roadmap order: Linux before SeaBIOS
"Stage L" (direct Linux boot) was done ahead of Stage 2's ATA and all of
Stage 3 because it was the shortest path to a real OS. Raised with the owner
on 2026-12-15, who said to continue but did not comment on the reordering as
such. The open part is what follows it: a disk for Linux guests (virtio needs
PCI or virtio-mmio; ATA needs neither) versus going back to SeaBIOS first.

## 11. Linux guests crash while loading modules on the development machine
Found 2026-12-15. On the Linux development machine (a VirtualBox guest on
the owner's Windows host, AMD Ryzen 7 7800X3D), Linux guests under KVM
intermittently crash inside the kernel's module loader: page faults on
addresses that should be mapped, corrupted pointers in the module list.
Seen identically with QEMU + KVM, with and without an APIC; never with QEMU in
software mode, and never with guests that load no modules. Conclusion: a
nested-virtualization fault in VirtualBox's emulation of AMD-V (most likely
missed TLB or nested-paging invalidation), not a vslop bug. Not proven at the
root-cause level. Consequences: module-heavy Linux tests (tests/test_iso_boot.sh)
run in CI, not here; and nested virtualization became a roadmap stage (N)
with its own test.

## 12. Secure Boot with Ubuntu 24.04's OVMF (open, 2026-12-19)

CI's Ubuntu 24.04 runner has OVMF 2024.02: with `OVMF_CODE_4M.fd` and
`OVMF_VARS_4M.ms.fd`, shim, GRUB and the signed kernel boot, but Linux
reports "secureboot: Secure boot disabled". Ubuntu 22.04's OVMF 2022.02
(the files run on Windows, with Ubuntu and Windows 11 guests) turns it on.
Likely: 24.04 enforces Secure Boot only in its SMM build
(`OVMF_CODE_4M.secboot.fd`), and vslop has no SMM. Open: confirm, then
either document 22.04's files (or `tools/build_ovmf.sh`) as the ones for
Secure Boot, or emulate SMM. Until then tests/test_uefi_flash.sh reports
the Secure Boot step as skipped with that OVMF.

## 13. UEFI variable store written under the device lock (open, 2026-12-19)

`fw_vars_poll()` (`src/dev/dev_fw.c`, the "uefi vars" row of
`machine_devs[]`) calls `host_save_file()` - a temporary file, an fsync
and a rename - from `machine_poll()`, with the device lock held. On a busy
or slow host disk that stalls every vCPU and the window for as long as the
fsync takes, against docs/CODING.md 3.2. It happens at most about once a
second while the guest writes variables (one second after its last flash
write, or ten after the first), so it is rare, but it is the pattern the
TPM's state file used to follow. The TPM's fix (SEC-013, 0.3) is the model:
under the lock only decide and copy the store into a buffer, and let a
thread that does not hold the lock write it (one pending write at most;
on failure mark it dirty again under the lock); at exit and before a
snapshot write it directly. Open: who and when (a candidate for 0.3 or
0.4).

## 14. Hyper-V enlightenments on WHP (open, 2026-12-20)

`-hyperv` (docs/HYPERV_ENLIGHTENMENTS.md) is written from documentation and
QEMU's WHPX code and runs on KVM; nothing of it has run on WHP. Only the
bench can settle: which synthetic processor features the owner's Windows
offers (`WHvGetCapability`, printed in vslop's "Hyper-V enlightenments"
line); whether Windows 11 boots with `-hyperv on` and with a list (the
2026-12-16 hang at the logo came from "Hv#1" *without* the features);
whether its idle CPU and boot time improve (`tools/hyperv_bench.ps1`); how
it behaves with `-smp 2` and with `-nested` (VBS); and whether snapshots
could save the state through the registers WHP names (synthetic timers
have none in the headers). Then: make `on` the Windows 11 preset's
default, or keep it opt-in. Owner: the test bench; target 0.4.
