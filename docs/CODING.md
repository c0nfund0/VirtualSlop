# Coding guidelines

How code in VirtualSlop should be written, by people and by AI agents. This
file describes where the code should go, not how it looks today. Where
today's code differs, the code is what changes: see "Refactor backlog" at
the end. AGENTS.md has the security rules in short, the working rules, the
project state and the module map; this file covers the code itself.

## 1. Architecture

**1.1 The machine has no host calls.** Device models, the BIOS, loaders
and the NAT logic run the same on every platform. They reach the host only
through the small platform contracts (`host_*`, `hv_*`, `hfs_*`,
`ctl_plat_*`, `gdb_plat_*`), never through `<windows.h>`, POSIX or
hypervisor APIs directly.

**1.2 One device, one module.** Each device or service is one module with
the same shape:
- a state struct holding all of its state, and no other mutable globals;
- `init`, `reset`, `save`, `load`, and its register handlers
  (`pio`/`mmio`/config space);
- interrupts raised only through the interrupt API, never by poking
  another module's state;
- registration with `bus_add_port()` / `bus_add_mmio()` / PCI;
- a header comment that says what the module implements and what it does
  not (unimplemented registers and features are listed, not guessed).

Modules talk to each other through explicit interfaces, not by including
each other's internals.

**1.3 Separate compilation units.** Every module is a `.h` that declares
its interface and a `.c` that implements it, compiled on its own. A
module's `.c` keeps everything no other file needs `static`; its `.h`
holds only what others use - the
functions and variables they call or read (as `extern`), and the types
and macros those need. A `.c` includes its own header first, then the
headers of the modules it uses; a header includes the headers its
declarations need, nothing more. `src/core/vslop_core.h` includes every
machine header at once, for the platform files and the tests.

**1.3a Layout.** The folders and their modules are listed once, in
AGENTS.md "Where things are". `src/plat.h` is what the machine needs from
the platform (`LOCK()`, `atom_t`, `SegReg`, `HostFile`); `src/core/` holds
the platform contract (`host_*`, `hv_*` in `core/base.h`); `src/host/` its
implementation per OS; `src/vslop.c` and `src/vslop_kvm.c` are the two
platform layers.

Includes are written from `src/` (`#include "dev/dev_pci.h"`), so every
compile has `-Isrc`. The Makefile builds one object per `.c` into
`build/obj/linux/` and `build/obj/win/` with dependency files; `build.bat`
compiles every `.c` of those folders. Tests build what they need from
`tests/srcs.sh` (`$MACHINE_SRCS`, `$CTL_SRCS`, `$HOST_POSIX`...); a test
that must change a module's compile-time knob (`VFS_MAX_NODES`,
`NU_BUF_BUDGET`, `NU_TO_GUEST`, `VNET_TO_BACKEND`) `#include`s that one
module's `.c` and leaves it out of the list (`srcs_except`).

**1.3b Adding a device.**
1. `src/dev/dev_foo.h`: SPDX line, a comment saying what is implemented
   and what is not, an include guard, `#include "core/base.h"` and the
   headers of the types it names; declare `foo_register()` (and whatever
   else other modules call).
2. `src/dev/dev_foo.c`: `#include "dev/dev_foo.h"` first, then what it
   uses (`core/bus.h`, `dev/dev_pci.h`, `core/guest_mem.h`, ...). One
   `static` state struct; everything not in the header `static`. Guest
   memory only through `core/guest_mem.h` (§2).
3. Registration: one row in `machine_devs[]` (`src/core/machine.c`):
   `foo_register` (which returns at once when its option is off), its
   reset, poll and exit-save functions or NULL. Each column runs in the
   table's order.
4. Snapshot: `snap_save_foo()` / `snap_load_foo()` in `dev_foo.c`, a new
   tag in `src/core/snap_fmt.h`, and one row in `snap_sects[]`
   (`src/core/vslop_snap_dev.c`, in file order; a `needed` function makes
   the section optional, as every section added after the format was set
   must be); or refuse the save in `snap_dev_check()` while the device is
   in use.
5. Options: one entry each in `opts_machine[]` (`src/core/options.c`:
   name, what it sets, help text; or an `OPT_H` hook to the module's own
   `foo_option()`), parsed and documented for both programs at once; then
   the `-config` key (`cfg_opts[]` in `src/core/vslop_config.h`;
   `tests/test_options.sh` checks every key is an option) and
   `vslop_mgr.py`'s list.
6. Tests: a unit test on the stub platform (`tests/control_stub.h`,
   linked with `$MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX`), a fuzz target
   in `tests/fuzz/build.sh`, and the script in the Makefile's `test`.
   Nothing else needs editing: the Makefile and `build.bat` pick up every
   `.c` under `src/dev/`.

**1.4 Platform files stay thin.** `vslop.c` (WHP) and `vslop_kvm.c` (KVM)
translate between the hypervisor and the machine. Anything that is not
hypervisor- or OS-specific (argument parsing, configuration, display
logic, CPU feature policy) moves out into shared modules: `cpu_topo.h`,
`cpu_pmu.h` and `dev_display.h` are the pattern to follow. The command
line is `src/core/options.c` (`opts_parse()`, `opts_usage()`; `-control`
and `-serial` in `src/ctl/ctl_options.c`); a platform file keeps only
its own options, in the `OptPlat` callback and help text it passes.

**1.5 Every device can be snapshotted.** A new device needs `save`/`load`
in the tagged-section format (`vslop_snap.h`) and a round-trip test before
it counts as done. Host-time anchors (timers, clocks) are re-based on load.

**1.6 Optional means optional.** A feature that not every VM needs (TPM,
USB, shared folders, GDB, control port) costs nothing when switched off:
no device on the bus, no thread, no open socket, no exit intercepted.

## 2. Security rules

vslop runs untrusted code on the owner's machine. The attackers are:
- **the guest**: every register write, ring, descriptor and byte of guest
  RAM, from several vCPUs at once;
- **the contents of files the user opens**: disk images, `.vbox` files,
  snapshots.cfg, a VDI's parent UUID, anything found next to a disk;
- **network peers**: control, serial, VNC and gdb clients, USB/IP servers,
  whatever answers the NAT.

What the owner names (the command line, vm.cfg's disk lines, a `.vbox`
given as the disk) is trusted. The rules below follow from that. AGENTS.md
"Security rules" is their short form; docs/REVIEW_PLAN.md section 0 is the
review checklist built on them.

The 0.2.0 audit's 25 findings (docs/audit/0.2.0/11_lessons.md) came from
six patterns. Each has a rule here and a fix to copy:

| Pattern | Rule | Example to copy (0.2.0 fix) |
|---|---|---|
| P1 A safe policy exists in one place but its sibling lacks it | 2.8, 2.9 | AUD-09: `-serial tcp:` only warned off loopback without a token; `stcp_parse_opt()` (`src/ctl/serial_tcp.c`) now refuses, as `vnc_parse_opt()` (`src/ctl/vnc.c`) did. AUD-13: `host_save_file()` (`src/vslop_kvm.c`, `src/vslop.c`) followed links where `rec_create()` (`src/host/host_record.c`) did not |
| P2 Unbounded work or values from outside | 2.3, 2.4, 2.5 | AUD-04: `vfs_notify()` (`src/dev/dev_virtiofs.c`) did up to 1 GB of I/O per doorbell; now `VFS_KICK_BYTES`, the rest from `vfs_poll()`. AUD-14: `-m` wrapped in `mb << 20`; now `RAM_MB_MAX` in `opt_m()` (`src/core/options.c`) |
| P3 A path found in a file treated like one the user typed; a path resolved twice | 2.7 | AUD-02/03: snapshots.cfg could name any host file; now `dsnap_path_inside()` (`src/disk/disk_snap.c`). AUD-19: `resolve()` in `tools/vslop_mgr.py` re-resolved after the check; now returns the checked path |
| P4 Thread ownership stated only in a comment, and wrong | 3.1 | AUD-01: `usb_pass_reply()` (`src/dev/usb_pass.c`) wrote into a transfer's buffer outside the lock (use-after-free); now copies under the lock, with `race_test()` in `tests/test_usb_pass.c` |
| P5 Untrusted text to the terminal; fail-open | 2.10, 2.11 | AUD-18: `vslop -snapshot VM list` (`src/disk/disk_snap_ops.c`) printed C1 controls; now `term_filter()`. AUD-21: VNC (`src/ctl/vnc.c`) used clock bytes when `host_random()` failed; now closes the connection |
| P6 Trust in the environment: pins, permissions, peers | 2.12 | AUD-20: `tools/build_ovmf.sh` pinned EDK2 by a tag; now by commit. AUD-16: the manager sent the control token to any listener on the port; `ctl_tcp_cmd()` (`src/manager_win.c`) now checks the listener's process first |

**2.1 Guest memory only through `guest_mem.h`.** No `ram + x`, no
pointer kept after the call that produced it, and every access
length-checked. `tests/test_guest_mem.sh` enforces part of this; reviews
enforce the rest.

**2.2 Read guest structures once.** Copy a descriptor or request into
local memory, then validate and use the copy. Another vCPU can change guest
memory between two reads (TOCTOU).

**2.3 Bound every number, and do the arithmetic in 64 bits and check it.**
Every number from the command line, a file, a peer or the guest has a
minimum and a maximum, checked where it is parsed (AUD-14: `-m` against
`RAM_MB_MAX`). Sizes, offsets and counts from the guest are `uint64_t`, and
every `a + b` and `a * b` on them is overflow-checked (use one helper set,
not ad-hoc checks). Ring indexes are reduced modulo the ring size before
use.

**2.4 Every loop driven by the guest has a bound and a work budget.**
Descriptor chains, ring walks, retries: each has a guard count; on hitting
it the device reports an error state and stops, it never spins. The work
done for one doorbell (bytes copied, requests served) has a budget; the
rest is continued from the device's poll, in order (`VFS_KICK_BYTES`,
`VGPU_KICK_BYTES`, `VNET_TX_WORK_MAX`, `E1K_TX_WORK_MAX`).

**2.5 Bounded host resources.** The guest can never make vslop allocate,
open or queue without limit. Each module has a documented budget (bytes,
handles, connections), as the NAT's 256 MB buffer budget does.

**2.6 The guest never ends vslop.** `die()` is for start-up and for host
failures that make continuing impossible. A malformed request from the
guest sets the device's error bits (or is ignored, as hardware would) and
is optionally logged once, rate-limited. Crashing on guest input is a
denial-of-service bug.

**2.7 Paths: the owner's are trusted, found ones are confined, each is
resolved once.** Guest file access happens only under a root the owner
named, one checked name at a time, with no following of links and reparse
points (`host_fs_*.h`). A path read from a file (snapshots.cfg, a `.vbox`
near an image, a VDI's parent) may only lead inside that VM folder, through
`dsnap_path_inside()`, or back to a disk the user named (SECURITY.md "Path
rule for VM folders"). Resolve a path once and open exactly what was
checked; never resolve it again after the check.

**2.8 Listeners.** Listening sockets bind to 127.0.0.1 unless the owner
names an address. Off loopback, a token or password is required: refused
at parse time without one, never only warned about. Tokens are random
(`host_random()`), compared in constant time, and never sent back to a
peer. A new listener applies the same rules as `-control`, `-serial tcp:` and `-vnc`
(`stcp_parse_opt()`, `vnc_parse_opt()`; `ctl_server()`'s rate limit), and
a test shows it.

**2.9 One helper per policy; a second copy is a bug.** Host files are
written by `host_save_file()` only (random temporary name created
`O_EXCL|O_NOFOLLOW` or `CREATE_NEW` without following reparse points, then
renamed over the target). Random bytes come from `host_random()`. When a
safe policy exists for one feature, its sibling uses the same code, not a
lookalike.

**2.10 Untrusted text to the terminal goes through `term_filter()`.** That
covers guest output (COM1, port E9h) and every string from a file or peer
that vslop, vslop-manager or a tool prints (snapshot names and notes, VM
names, import notes).

**2.11 Fail closed.** On an error, refuse or close; never continue with a
weaker fallback (no clock bytes when the RNG fails, no warning where a
sibling refuses).

**2.12 Trust nothing in the environment unchecked.** Pin downloads by
commit or hash (§8). Re-apply a folder's permissions before trusting what
is in it (AUD-07: `wacl_vm_dir_secure()`). Check who a peer is before
sending it a secret.

**2.13 A threat note per feature.** Each new feature that takes input from
an attacker named above gets a short threat note in SECURITY.md, as the
existing feature sections have: who can attack it, what it trusts, and what
limits it (budgets, confinement, authentication).

**2.14 A test that fails before the fix** (§7.1) comes with every
security fix.

## 3. Concurrency

**3.1 Write down who owns what, and test it.** Every piece of shared state
has a comment naming the lock that protects it, or the single thread that
owns it, and memory shared between threads is written only under that lock
or by that owner. A comment is a claim: back it with a race test
(`tests/fuzz/race_ahci.c`, `race_test()` in `tests/test_usb_pass.c`).
Cross-thread handoff goes through documented queues or atomics, as the
NAT's sender thread does.

**3.2 Keep the device lock short.** Never block on host I/O, a sleep or
another lock while holding it. Work that may block goes to a helper thread
with a bounded queue.

**3.3 Partition-wide hypervisor state changes only while every vCPU is
stopped.** Exception bitmaps, memory maps and CPUID tables are examples.
The GDB crash of 2026-12-17 came from breaking this.

**3.4 New threaded code runs under TSan** in `make test`.

## 4. The hypervisor layer

**4.1 Check every hypervisor call.** Every `WHv*` / `ioctl` result is
checked. On failure, report the call, the HRESULT or errno, and the vCPU
in one line.

**4.2 Verify API names against the real headers.** Never write struct
fields, enum values or register names from memory. Compile them against
the real headers (MinGW's or the Windows SDK's) before pushing. A recalled
field name that does not exist broke the Windows build on 2026-12-17.

**4.3 Behaviour of the hypervisor is a hypothesis until run.** What WHP
accepts at run time (register combinations, event injection) is settled by
an experiment on real hardware, recorded in `docs/WHP_VERIFY.md` with the
result.

**4.4 Unknown exits and MSRs are reported, not ignored.** A rate-limited
log line names the exit or MSR. Where real hardware would raise a fault,
the guest gets #GP.

## 5. Errors and logging

**5.1 One logging facility with categories** (`VSLOP_DEBUG=net,intr,...`).
It is off by default, switchable at run time through the control port, and
rate-limited. Use it instead of `fprintf(stderr)` scattered around the
code: `vlog(LOG_WARN, "e1000e: ...")` (core/log.h, included by core/base.h; it adds "vslop: " and
the newline; `VSLOP_LOG=error|warn|note|debug` filters by level),
`log_once()` / `log_limit(n, ...)` instead of a `static int told`, and
`log_debug("net", ...)` for a trace's lines (older call sites: backlog 4).

**5.2 Errors are values.** Functions return status codes and callers
check them. A failed operation that still says "OK" is a bug; the snapshot
truncation of 2026-12-17 was one.

**5.3 User-facing messages say what to do.** For example: "-share sh:
cannot open D:\x (access denied)", not "error 5".

## 6. Style

- C11 (`-std=gnu11`) and fixed-width integer types for anything with a
  size.
- No VLAs. No `alloca`.
- Endianness only through the `rd16`/`wr32`-style helpers.
- `const` wherever it fits.
- A function does one thing. Over about 80 lines, it is probably two.
- Names say what something is: `e1k_tx_run(q)`, not `run2()`.
- **Comments explain why and state invariants.** History ("bench report
  19:29 found...") belongs in commit messages and docs/BENCH_REPORTS.md.
  A comment says what is true now and why the code must be this way.
- **Warnings are errors in CI:** `-Wall -Wextra -Werror`, plus
  `-Wconversion` and `-Wshadow` for new modules. Never silence a warning
  without a comment saying why it is wrong.
- Hardened builds: `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2`,
  ASLR, DEP and CFG on Windows (`/guard:cf` with MSVC).

## 7. Tests

**7.1 No change without a test.** A bug fix comes with a test that fails
before the fix and passes after it. Say so in the commit message.

**7.2 Prefer tests that need no hypervisor.** Drive device models through
their register interface with a stub platform (the `tests/*_stub.h`
pattern). Hypervisor and hardware tests come on top, never instead.

**7.3 Every parser and device gets a fuzz target** (`tests/fuzz/`). Its
reproducers live in `tests/fuzz/repro/` and run in `make test`.

**7.4 `make test` stays green, and fast.** Run it before every push. Slow
or network-dependent tests skip cleanly with a reason, and CI says which
ones skipped.

**7.4a Scoped tests while developing: `make test-changed`** (when to run
which: AGENTS.md rule 9). `DRY=1` shows the choice first, `EXTRA=1` adds
the guest tests kept out of `make test`. It runs `make` and then the tests that cover the files changed since the
merge-base with `origin/bootstrap` (`BASE=REF` for another base). How a
test's coverage is found (`tools/test_changed.py` has the details):
- its own files: the script, the tests/ files it builds or runs, what
  those `#include` from tests/; changing any of them runs it;
- src/ files named anywhere in the script or its `tests/test_*` files
  (comments count), `srcs_except` arguments and `#include`d headers; a
  module is its `.c` and `.h` together. `$MACHINE_SRCS`/`$CTL_SRCS` do not
  count (nearly every unit test links them); `$HOST_POSIX` etc. do;
- a script that runs `build/vslop` covers `src/vslop_kvm.c`;
- `# covers: PATTERN ...` on line 3 of a script adds files (fnmatch, `*`
  crosses folders). Give one to a guest test whose subject it does not
  name by path, and keep it current when a test starts to cover more.
  `# covers-all:` is for checks over every file (test_guest_mem.sh);
- fuzz targets: what `tests/fuzz/fuzz_TARGET.c` names and includes, plus
  `# fuzz-covers TARGET:` lines in `tests/test_fuzz_repro.sh` (the targets
  sharing fuzz_vslop.c); reproducers and seeds run their target.
Escalation: src/core/base, guest_mem, bus, machine, vslop_core.h,
src/plat.h, the Makefile and tests/srcs.sh run all of `make test`;
the platform files, src/host/, tests/control_stub.h, stub_host_disk.h and
build.bat add a smoke set (test_guest_mem, bootdemo, linux_boot, control,
snapshot); a src/ file no test names runs the smoke set; docs (`*.md`,
`docs/`) run nothing (there is no docs check); a workflow file runs
test_release_tool.sh (actionlint). CI's pull requests use the same
selection (`--ci-plan`, docs/CI_RUNNER.md), so a `# covers:` line that is
missing also leaves a change untested in CI until the nightly run. Examples: `dev_ahci.c` ->
test_ahci, test_guest_tools, test_disk_safety_linux, fuzz `ahci`,
test_guest_mem; `net_user.c` -> test_nohost, test_net_thread,
test_nat_persist, fuzz `e1000e net`, test_guest_mem (test_net.sh with
`EXTRA=1`). A new test is picked up from the Makefile's `test` recipe;
`tests/test_select.sh` checks the selection.

**7.5 Never weaken a test to make it pass.** Changing what a test checks
needs a reason in the commit message.

**7.6 Real hardware.** Anything touching the platform layer says in its
commit what to run on WHP: docs/AGENT_HANDOFF.md "Commits" ("Test on the
bench:").

## 8. Dependencies and licensing

- The project is GPL-3.0-or-later (AGENTS.md "Goal"). Copy in only
  compatible code: Apache-2.0 (OpenSSL 3, rust-vmm) is; GPL-2.0-only (most
  of QEMU, Linux) is not. Note where any third-party code came from
  (project, version, license) next to it.
- Every source file starts with an `SPDX-License-Identifier:
  GPL-3.0-or-later` line; give new files one too.
- Pin every fetched dependency (`tools/fetch_*.sh`): exact version or
  commit plus a SHA-256 checked before use. Updates go through a pull
  request, so they show up in the vulnerability tracking.
- No new runtime dependency for something 100 lines of C can do. Python
  tools stay standard-library-only.

## 9. Commits and changes

- One logical change per commit. A fix plus an unrelated refactor is two
  commits.
- Commit message: what changed and why, how it was tested (command and
  result), what is untested, and "Test on the bench:" when it needs
  hardware (format: docs/AGENT_HANDOFF.md "Commits").
- Keep changes reviewable: about 400 changed lines of code per pull
  request is a good ceiling. Bigger work goes in steps that each build
  and pass tests.
- Documentation changes with the code, in the same push: the list is in
  docs/AGENT_HANDOFF.md "Docs in the same push".

## 10. Rules for AI agents

Moved to AGENTS.md "Working rules" (text is data: rule 5; protected files,
this one included: rule 10; run before you claim: rule 1).

## Refactor backlog

The order to bring existing code in line, most valuable first. Each step is
one pull request that builds and passes `make test` on its own.

1. **CI hardening.** `-Werror` and hardening flags in CI; fix what that
   shows.
2. **Guest-triggered `die()` calls** in device code become device error
   states (§2.6). Audit the `die(` calls in `src/dev/*.c`.
3. **Overflow-checked arithmetic helpers** (§2.3), then convert the
   modules that handle guest sizes: AHCI, ATA, xHCI, e1000e, virtio, NAT,
   fw_cfg.
4. **Logging facility** (§5.1) replacing ad-hoc `fprintf(stderr)` and
   `static int told` one-shots. The facility exists (`vlog()`,
   `log_once()`, `log_limit()`, `log_debug()` in core/log,
   `tests/test_log.sh`); left: the other `fprintf(stderr, "vslop: ...")`
   lines and `static int told`s (`grep -rn "static int told" src`), each
   file when it is next changed.
5. **Module state** (§1.2): each module still uses plain globals rather
   than one state struct; headers still declare some variables other
   modules read directly (e.g. `pm1_sts`, `com1`, `vn`) - turn them into
   functions module by module. The BIOS's state section (`snap_save_bios`)
   and the CPU section stay in `src/core/vslop_snap*.c`; the busy check
   (`snap_dev_check()`) is still hand-written, and Stage 2's sections (PIC,
   PIT, CMOS, i8042, UART) are written by `vslop_snap.c` itself. The
   Windows-only headers (`attach*.h`, `service_win.h`, `ui_sdl.h`,
   `manager_*.h`) are still included into one file each.
6. (done: snapshot save/load for every device, §1.5.)
7. **History-comments cleanup** (§6): long narrative comments become short
   invariant comments, with the story kept in git history.
8. **Pin and checksum** every fetched dependency (§8).
