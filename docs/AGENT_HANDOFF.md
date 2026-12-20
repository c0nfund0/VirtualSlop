# Working alongside the test bench

Instructions for the coding agent that writes features on another machine
and brings them to `bootstrap` through pull requests (the "feature agent"). Read AGENTS.md first
(its security and working rules apply here unchanged); this file adds the
protocol for working in two places at once.

## Who does what
- **Feature agent** (you): writes code, unit tests and docs on a
  `feature/*` branch and opens a pull request into `bootstrap`
  (c0nfund0/VirtualSlop); the owner merges it.
- **Test-bench agent**: checks `origin/bootstrap` and open pull requests'
  branches every minute, pulls each new push and tests it on real virtual
  machines on WHP. It writes the
  results back into the repository and pushes them.

## Handing work to another agent
Use GitHub's `bootstrap` for merged work and the pull request's head
commit for work in progress. Check the commit before relying on a test
result. A session transcript can help explain a decision, but record the
decision in the repository so the next agent can find it.

When a significant task ends, update the relevant files under "Docs in
the same push" and leave the tests run, skips and remaining work on the
pull request. For work handed over mid-task, include the branch and
commit tested. Independent reviewers stay read-only and give their report
to the owner or coordinating agent (docs/REVIEW_POLICY.md). The feature
agent records resulting changes and the bench records WHP results.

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
   before pushing your branch.
2. `make` with no new warnings. CI's gcc is newer than most: implicit
   declarations, int conversions and incompatible pointers are errors
   there (a recent CI break: `tests/test_tpm.c` missed an include). Build
   once with the flags in the environment (not on make's command line,
   which would drop the Makefile's `-std=gnu11 -Wall -Wextra`):
   `CFLAGS="-O2 -Werror=implicit-function-declaration -Werror=int-conversion -Werror=incompatible-pointer-types" make`.
   Test programs built by `tests/*.sh` do not all see these flags; the
   pull request's checks show what CI thinks: fix a red one before asking
   for the merge.
3. Run `make test-changed` during development and before handoff
   (AGENTS.md rule 9, docs/CODING.md 7.4a). If CI cannot cover the full
   suite before merge, run `make test` locally. Record skips and failures
   in the commit message.
4. If MinGW-w64 is installed, `make` also builds `vslop.exe`; make sure it
   compiles, since that is what the bench runs.

## Commits
- One feature or fix per commit, so a failing one can be found and
  reverted alone. The message as docs/CODING.md 9 describes.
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
  what was never run (AGENTS.md rule 1). The bench trusts this list to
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
  when a feature first runs; CHANGELOG.md: an entry.
- SECURITY.md: the feature's threat note (docs/CODING.md 2.13), and the
  "Open items" table when something is left open.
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

## Branches and pull requests (owner, 2026-12-19)
- **Every change goes through a pull request.** Work on a branch
  `feature/<short-name>` (never `main`/`master`: AGENTS.md "Git setup"),
  push it to origin, and open a pull request into `bootstrap` with
  `gh pr create`: what changed, why, what was tested where (unit, Wine,
  KVM, WHP) and what was not, and a "Test on the bench:" note when WHP
  matters (section "Commits").
- **Nobody pushes to `bootstrap` directly**, and agents never merge: the
  owner merges after the checks pass (or turns on auto-merge for the pull
  request). The repository's ruleset on `bootstrap` requires a pull
  request, passing checks (Linux tests, Windows build, CodeQL: no new
  alert of Medium or higher; docs/CI_RUNNER.md lists them), signed commits, and no force-push or
  deletion.
- **Merge method:** "Create a merge commit" or "Squash and merge", never
  "Rebase and merge": GitHub does not sign rebased commits, and the
  ruleset refuses unsigned ones.
- **Every commit is signed** (SSH or GPG; AGENTS.md working rule 4). Set up
  signing before the first push from a new machine.
- A red check is fixed on the same branch (new commits, no force-push);
  the pull request updates itself.
- The bench tests pull requests' branches as it did `feature/*` branches;
  its reports name the branch, and a WHP FAIL blocks the merge.
- The bench's own commits (docs/BENCH_REPORTS.md) come in through pull
  requests too; a short result can instead be a comment on the pull
  request it tested.
- After the merge, delete the branch (GitHub's button, or
  `git push origin --delete feature/<name>`).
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
AGENTS.md working rule 4: the commit identity, and no tokens or personal
data in the repository, commit messages or test command lines.
