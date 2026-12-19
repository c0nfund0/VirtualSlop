# Working alongside the test bench

Instructions for the coding agent that writes features on another machine
and pushes them to `bootstrap` (the "feature agent"). Read AGENTS.md first;
this file adds the rules for working in two places at once.

## Who does what
- **Feature agent** (you): writes code, unit tests and docs, pushes to
  `origin/bootstrap` (c0nfund0/VirtualSlop).
- **Test-bench agent**: checks `origin/bootstrap` every minute, pulls each
  new push and tests it on real virtual machines on WHP. It writes the
  results back into the repository and pushes them.

## What the bench has
- The bench agent runs in an Ubuntu 22.04 guest that itself runs in vslop
  on the owner's Windows 11 host (AMD Ryzen 7800X3D, WHP). That guest has
  no `/dev/kvm`.
- Through the host-side instance manager (`tools/vslop_mgr.py`, client
  `tools/vslop_mgrctl.py`) it builds `vslop.exe` with MinGW, uploads it and
  starts test VMs on WHP:
  - a Windows 11 Home guest (`-tpm`, `-kbd fi`, `-smp 2`);
  - an Ubuntu 22.04 guest started with `-nested`, which has a working
    `/dev/kvm`. The Linux/KVM tests run there under nested KVM: `make test`,
    `tests/test_linux_boot.sh`, `test_ahci.sh`, `test_net.sh`,
    `test_usb.sh`, `test_virtiofs_linux.sh`, `test_iso_boot.sh`.
- It drives guests through the control port (`tools/vslop_ctl.py`: keys,
  mouse, screenshots, `stat`, `regs`, pause/resume, `gdb`, `debug` traces)
  and COM1 over TCP (`-serial tcp:`).
- Test instances are always `-net user,nohost`. Disk images and ISOs can
  only come from the manager's images and disks folders.
- The host's D: drive is nearly full. Do not ask the bench for anything
  that needs big new files (new ISOs, large disk images, big downloads).
- The owner's own development VM is the "stable" instance. Agents never
  restart or stop it.
- First results on WHP (2026-12-17) are in docs/STATE.md (AGENTS.md "Current state" is its short table).

## Before each push
1. `git pull --rebase origin bootstrap` before starting work and again just
   before pushing. The bench pushes too.
2. `make` with no new warnings. CI's gcc is newer than most: implicit
   declarations, int conversions and incompatible pointers are errors
   there (a recent CI break: `tests/test_tpm.c` missed an include). Build
   once with the flags in the environment (not on make's command line,
   which would drop the Makefile's `-std=gnu11 -Wall -Wextra`):
   `CFLAGS="-O2 -Werror=implicit-function-declaration -Werror=int-conversion -Werror=incompatible-pointer-types" make`.
   Test programs built by `tests/*.sh` do not all see these flags, so
   also check both CI workflows after pushing and fix a red run at once.
3. `make test` (the full suite: before a push only; while developing,
   `make test-changed` runs just the tests covering what you changed,
   docs/CODING.md 7.4a). Tests that need what your machine lacks skip;
   say which skipped in the commit message.
4. If MinGW-w64 is installed, `make` also builds `vslop.exe`; make sure it
   compiles, since that is what the bench runs.

## Commits
- One feature or fix per commit, so a failing one can be found and
  reverted alone. Never force-push; never rewrite pushed history.
- Message: what changed and why, then what was run where.
- End every commit that needs a real hypervisor with a paragraph headed
  `Test on the bench:`. For each test give:
  - the guest: Windows 11, Ubuntu (nested KVM), or an ISO/image that is
    already in the images folder (name it; do not ask for a new download);
  - the exact vslop command line (all options), or the test script to run
    in the nested-KVM Ubuntu guest;
  - what to do in the guest (commands, keys, control-port commands);
  - what result means pass, and what to capture on failure (for example
    `VSLOP_DEBUG=stat,net` output, `regs`, a screenshot).
- Say plainly what was already run (and where: unit test, Wine, KVM) and
  what was never run (AGENTS.md rule 5). The bench trusts this list to
  decide what to test.
- Commits that need no hypervisor (docs, unit-test-only changes) say so:
  `Test on the bench: nothing needed.`

## Docs in the same push
Update these in the same push as the feature, not later:
- AGENTS.md "Current state": the feature's row in the table (where it
  has run; what has never run on WHP), and its entry in docs/STATE.md:
  what the feature is and how far it has been tested. Mark anything not
  run on a hypervisor "never run on WHP" / "never run on KVM" in bold, as
  the existing entries do. Only the bench (or the owner) removes those
  marks. Add new files to the "## Files" list.
- docs/ROADMAP.md: move the step it belongs to.
- docs/USAGE.md: new options and usage; README.md: its feature table
  when a feature first runs.
- docs/status.js: status and note of what moved; "drafted" until it has
  run on WHP, never "done" or "passed" from your side alone. This file
  drives the website (https://c0nfund0.github.io/VirtualSlop/, GitHub Pages
  from `docs/` on `bootstrap`).
- docs/guide.html, the user guide on the website: a section for every
  user-facing feature (what it is for, exact example commands, what has
  been tested, shown in the heading's badge), and its "Usage scenarios"
  section when a feature changes how a scenario is done or adds one.
  New option = new or updated guide section, in the same push.
- The bench updates the same files when its runs change a feature's
  tested state (badges, status.js, README, ROADMAP). After a pull, keep
  its wording; do not mark a feature untested again unless you changed it.
- New source files start with an `SPDX-License-Identifier:
  GPL-2.0-or-later` line.
- AGENTS.md rule 2: new hardware is a module registered on the bus, not
  more core. Rule 6: build products only in `build/`.

## How the bench reports back
This repository is the only channel between the two agents.
- Reports go in docs/BENCH_REPORTS.md (on `bootstrap`), newest first, one
  entry per tested push, headed
  `## YYYY-MM-DD HH:MM - <short hash(es)> - PASS|FAIL|PARTIAL` (with the
  branch name for a feature branch). A failure gives the symptom, a short
  log excerpt, the suspected cause with file:line, and "fixed in <hash>"
  or "OPEN - feature agent please fix". OPEN items are also listed in its
  "## Open" section.
- After every `git pull`, read docs/BENCH_REPORTS.md before starting new
  work, and fix OPEN items first. A fix commit says "Fixes bench report
  YYYY-MM-DD HH:MM" and moves the item from "Open" to "Done" in the same
  commit.
- Questions and test requests to the bench go under "Test on the bench:"
  in the commit message, or in the "## Requests" section of
  docs/BENCH_REPORTS.md.
- The bench also updates AGENTS.md "Current state" and docs/STATE.md
  (removes the "never run" marks its runs settle) and ROADMAP.md / status.js where they apply.
- It fixes small bugs itself, with their own commits and tests, and
  pushes them; read `git log` after every pull too.
- If both agents changed the same doc paragraph, a rebase conflict follows:
  keep both facts, merge the wording, drop neither side.

## Branches
- Small, safe changes go straight to `bootstrap`.
- Larger or risky features go to a branch `feature/<short-name>` pushed to
  origin. Never use the names `main` or `master` (this environment's push
  tooling refuses them).
- The bench watches `bootstrap` and every `feature/*` branch on origin
  every minute and tests new pushes on either. Its reports about a branch
  name the branch in the entry heading.
- When a feature branch gets a PASS entry in docs/BENCH_REPORTS.md, you
  merge it into `bootstrap` (fast-forward or merge commit) and then delete
  the branch on origin. Never force-push, never rewrite pushed history.
- The bench does not merge feature branches itself unless the owner says
  so.

## What the bench cannot do (ask the owner)
- Anything that needs the host's desktop or the vslop window itself, other
  than what the control port gives (keys, mouse, screenshots).
- Restarting or reconfiguring the stable instance or the host (for example
  switching the Windows hypervisor on or off).
- Large downloads or new big files on the host.
- Anything with real hardware beyond the VMs (other PCs, USB devices).
Put such requests in docs/QUESTIONS.md or ask the owner directly, batched,
with exact commands and files.

## Account safety
- Commit with the repository's configured git identity. Do not use any
  Claude/Anthropic account details for commits, issues or pushes (AGENTS.md
  rule 4).
- Never put tokens, passwords, control-port secrets, host addresses,
  e-mail addresses or other personal data into the repository, commit
  messages or test command lines. Write `token=SECRET` where a token goes.
