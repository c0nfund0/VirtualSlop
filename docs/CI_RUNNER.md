<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# CI: what runs where, and the self-hosted WHP runner

## What runs when (owner, 2026-12-19; each code version once, 2026-12-22)

Each version of the code is tested once. `tools/ci_reuse.py` asks GitHub's
API (this repository's own runs only) whether a run that passed already
covered the same code - two commits whose differences are docs only (the
files `tools/test_changed.py` treats as docs, except `.github/workflows/`,
which count as code) - and the workflows skip the repeat, saying in the
run's summary which run they reused. Any doubt (an API error, a fork's
run, a pull request that was behind `bootstrap`, a compare too large to
list) runs the tests. `tests/test_ci_reuse.sh` checks these rules offline.
CodeQL is not part of this: it runs every time.

Each change is tested in full once, not on every push of every branch.

| When | What runs |
|---|---|
| Push to a branch other than `bootstrap` | Nothing (open a pull request). |
| Pull request into `bootstrap` | `windows-build.yml` (MSVC and MinGW builds); `linux-tests.yml` in mode **selected**: its `plan` job runs `tools/test_changed.py --ci-plan` on the pull request's merge commit against `bootstrap` (`HEAD^1..HEAD`) and picks the tests that cover the changed files, guest tests kept out of `make test` included (`test_net.sh` with both cards); they are shared out between as many make-test jobs as they need (`tools/test_shard.py --shares-needed 4`, one per ~15 minutes of tests); sanitizers runs only the guests among them; windows-native only the programs of the picked tests (test_config, test_virtiofs, test_tpm, test_attach, test_close, test_manager). A change to the files everything is built on (docs/CODING.md 7.4a: `src/core/base`, `guest_mem`, `bus`, `machine`, `vslop_core.h`, `src/plat.h`, the Makefile, `tests/srcs.sh`), to `linux-tests.yml`, `tools/test_changed.py` or `tools/test_shard.py` runs mode **full** instead. `fuzz.yml`: 60 s for each target whose sources changed (every target for `fuzz.yml` or `tests/fuzz/build.sh`). workflow-lint always. CodeQL default setup (GitHub's). Docs only: workflow-lint and CodeQL; the builds are skipped and every other required check reports in seconds. A new push to the pull request cancels its older runs. |
| Push to `bootstrap` (a merge) | When the merged pull request was up to date with `bootstrap` (its branch contained `bootstrap`'s tip, so the merge is exactly the code its runs tested) and passed: `windows-build.yml` skips its builds and `linux-tests.yml` is mode **none**. Otherwise `windows-build.yml`; `linux-tests.yml` in mode **smoke**: make-test (0/4) builds everything (the `vslop-windows-mingw-0` artifact) and runs `test_linux_boot.sh` and `test_bootdemo.sh`; workflow-lint. `codeql-gate.yml`. Then `dev-build.yml` (both workflows passed), unless the `dev` build's commit has the same code (docs only since). |
| Nightly, 02:17 UTC | `linux-tests.yml` in mode **full** on `bootstrap`, unless a full run (a nightly or a release) already passed on the same code (mode **none**: every job reports in seconds); `fuzz.yml`: 5 minutes for each target `tools/test_changed.py` picks for the changes since the last successful nightly fuzz run (none for docs only), every target on Sundays or when there is no earlier nightly success. |
| Release (`release.yml`) | `linux-tests.yml` in mode **full** on the commit to release (`workflow_call`, about 15-30 minutes; `reuse: true`, so mode **none** when a nightly or earlier release passed on the same code, e.g. only the CHANGELOG changed since), before the tag is made (Run workflow) and before `release-build.yml`; nothing is tagged, built or published unless it passes (docs/RELEASING.md). |
| Run workflow (Actions > Linux tests) | Mode **full** (or smoke, if chosen) on the chosen branch. |

Mode **full** is what every push ran until 2026-12-19: all of `make test`
four ways, the guest tests kept out of it, sanitizers over all their
guests, windows-native over every program. A selection can miss a test
whose coverage is not written down (`# covers:` lines, docs/CODING.md
7.4a); the nightly run catches it, at the latest before a release.

### Required checks (the `bootstrap` ruleset)

Every job of `linux-tests.yml` reports a status in every mode, so the
names the ruleset requires never stay "Expected": the four make-test jobs
run and finish in seconds when their share is empty, and sanitizers and
windows-native are skipped by a job-level `if:` when nothing is selected
for them (GitHub counts a job skipped that way as passed; a workflow that
is not started at all would leave its checks waiting). The fuzz jobs are
named per target and vary, so they are not required checks.

Required: `make-test (0/4)`, `make-test (1/4)`, `make-test (2/4)`,
`make-test (3/4)`, `sanitizers`, `workflow-lint`, `windows-native`,
`mingw-build`, `msvc-build`, `Analyze (c-cpp)`, `Analyze (python)`,
`Analyze (rust)`, `Analyze (actions)`. (`plan` may be added; the others
already fail when it fails.)

Caches: restored by every run, saved only by a push to `bootstrap` (a
merge): never by a pull request, the nightly run, Run workflow or a
release's call; release builds use none. Every job tests the run's own
commit (`github.sha`); no workflow takes a commit or branch as an input.

## What runs where

| Workflow / job | Runner | What it runs |
|---|---|---|
| `linux-tests.yml` plan | `ubuntu-24.04` | The mode (above) and, for a pull request, the selection; the run's summary lists it. |
| `linux-tests.yml` make-test (4 jobs) | GitHub `ubuntu-24.04` with KVM | Mode full: `make` (Linux and MinGW builds), all of `make test` split four ways by `tools/test_shard.py` (balanced by `tests/test_times.txt`, a test that is not in it by a guess from its name; a test is stopped after 20 minutes, `TEST_LIMIT`; each job times its tests into the `test-times-N` artifact and lists its slowest) (with `CONTROL_WINE`, `GDB_WINE`, `TPM_WINE`, `VIRTIOFS_WINE` = 1 under `xvfb-run`), plus the guest tests kept out of `make test`: `test_linux_boot.sh`, `test_iso_boot.sh`, `test_net.sh` (e1000e and virtio), `test_virtiofs_linux.sh`. The step summary lists every SKIP. Mode selected: `test_linux_boot.sh`, then the plan's tests, shared out with `tools/test_shard.py K N --tests FILE`; a job with an empty share stops after its first step. Mode smoke: job 0 only, `make` + `test_linux_boot.sh` + `test_bootdemo.sh`. |
| `linux-tests.yml` sanitizers | `ubuntu-24.04` with KVM | `build/vslop` itself built with ASan + UBSan, booting real guests (bootdemo, Linux, ISO, snapshots, AHCI, USB, SMBIOS, UEFI flash, power button, disk safety, guest tools disc, virtio GPU, virtio-fs, network). Mode selected: only the picked guests among these; skipped when none. |
| `linux-tests.yml` windows-native | GitHub `windows-2025` | The MinGW test programs from make-test, run natively: `test_config.exe`, `test_virtiofs.exe` (on NTFS), `test_tpm.exe`, `test_attach_win.exe`, `test_close_win.exe`, `vslop-manager.exe --selftest`. Mode selected: only the programs of the picked tests; skipped when none. |
| `codeql-gate.yml` | GitHub `ubuntu-24.04` | After every push to `bootstrap`: waits for GitHub's CodeQL default setup (C/C++, Python, Rust, Actions) to analyse the commit, then fails on any open Critical or High alert (`tools/codeql_gate.sh`; Medium and lower are warnings in the summary). Alerts are fixed, or dismissed with a reason with the owner's OK. Pull requests: the branch ruleset "Require code scanning results" (High or higher), set by the owner. Locally, before pushing: `sh tools/codeql_gate.sh --local` runs the pinned CodeQL CLI (tools/fetch_codeql.sh, hashes in tools/third_party.lock) on the working tree - uncommitted changes included - into build/codeql/, and fails on any Critical/High result in the files changed vs the merge-base with the ref that GitHub has not dismissed there (needs gh + GITHUB_REPOSITORY for the dismissal subtraction; without them nothing is subtracted, fail closed). The C/C++ database is traced through a throwaway build (`make B=build/codeql-trace`); `--keep-db` reuses build/codeql/db-*. Local whole-tree results can differ from GitHub's build trace, so unchanged files are only warnings; CI's whole-branch gate stays authoritative. |
| `windows-build.yml` | `windows-2025` | `build.bat` with MSVC (the `vslop-windows` artifact) and with MinGW, and `vslop-agent.exe`. |
| `fuzz.yml` | `ubuntu-24.04` | libFuzzer with ASan + UBSan, one job per target (`tests/fuzz/build.sh`'s list): 60 s per selected target on a pull request, 5 min nightly per target changed since the last nightly (every target on Sundays), any length by hand. |
| `release.yml` | `ubuntu-24.04`, `windows-2025` (via `release-build.yml`) | A `vX.Y.Z`/`vX.Y.Z-rcN` tag push, or Run workflow with a tag name: checks the tag against `src/version.h`, runs the whole suite on the commit (`linux-tests.yml`, mode full), makes the tag (Run workflow) only then, builds every release file from clean checkouts, attests them, makes a **draft** release (docs/RELEASING.md). |
| `dev-build.yml` | the same | After "Linux tests" and "Windows build" both pass on a push to `bootstrap` (`workflow_run`; pull requests and forks are refused by its gate): the same build, published as the "Development build" pre-release (tag `dev`). |
| `whp-bench.yml` | **owner's machine** (self-hosted, labels `self-hosted, windows, whp`) | `build.bat`, then `tests/whp_smoke.py`: bootdemo on real WHP through the control port. Off until set up (below). |

Every test in `make test` runs in mode full; a pull request runs those
that cover it. The fuzz reproducers in `tests/fuzz/repro/` and the seed
corpora run there too (`tests/test_fuzz_repro.sh`, plain gcc +
ASan/UBSan, no clang needed; in mode selected only the changed targets).

### What cannot run on hosted runners, and why

- **vslop.exe on WHP.** Hosted Windows runners have no Windows Hypervisor
  Platform (no nested virtualization there). `src/vslop.c`'s hypervisor,
  window and console code runs only on the owner's machine: by the bench
  agent, and with `whp-bench.yml` once the runner is set up.
- **The Windows socket tests natively** (`test_control_net`, `test_gdb_net`):
  their drivers are shell scripts with the Python client and stock gdb.
  They run under Wine in make-test instead.
- **The `-service` mode and the manager's Install as service.** They need
  an administrator, and a hosted runner's service manager is not one to
  install test services into. Only `--dry-run` runs (manager self-test).
- **Long fuzzing.** Five minutes per target per night. Longer runs are
  done by hand (`tests/fuzz/run.sh`, or `fuzz.yml` with a longer
  `seconds`).

## Setting up the self-hosted WHP runner (owner)

The repository is public. A self-hosted runner runs whatever code the
triggering commit contains, so it must never run a pull request from a
fork: a stranger's pull request would run their code on your machine.
`whp-bench.yml` is built for that:

- It runs only on a push to `bootstrap` or when started by hand. Only
  people with write access can do either. It has no `pull_request` or
  `pull_request_target` trigger. **Never add one**, nor any other trigger an
  outsider can cause (`issue_comment`, `workflow_run`).
- Its job runs only in `c0nfund0/VirtualSlop` (forks copy the file) and
  only when the repository variable `WHP_RUNNER` is `on`.
- It uses no secrets, and its token is read-only.

Steps:

1. **Repository settings** (Settings > Actions > General):
   - "Fork pull request workflows from outside collaborators": **Require
     approval for all outside collaborators**. This covers the hosted
     workflows; the WHP one cannot be triggered by a pull request at all.
   - "Workflow permissions": **Read repository contents and packages
     permissions**.
2. **A low-privilege account** on the Windows machine, e.g. `ghrunner`: a
   standard user, not an administrator, with no access to your own files
   or VM disks. Unverified: whether WHP needs more than a standard user.
   If `vslop.exe` fails with "access denied" when it creates the
   partition, add the account to the local **Hyper-V Administrators**
   group, but not to Administrators.
3. **Prerequisites**, installed for all users:
   - Visual Studio 2022 Build Tools with the "Desktop development with
     C++" workload (MSVC + Windows SDK).
   - Git for Windows.
   - Python 3 on PATH as `python`.
   - The **Windows Hypervisor Platform** feature turned on (it already is
     for vslop).
4. **The runner** (Settings > Actions > Runners > New self-hosted runner >
   Windows x64). Download it to a folder on a drive with a few GB free;
   D: is nearly full, so use C: or free space first. Check the download's
   SHA-256 against the one the page shows, then configure it as a service
   running as that account:

       cd C:\actions-runner
       .\config.cmd --url https://github.com/c0nfund0/VirtualSlop --token TOKEN_FROM_THE_PAGE `
           --name vslop-bench --labels whp --work _work `
           --runasservice --windowslogonaccount .\ghrunner --windowslogonpassword PASSWORD

   The runner adds the labels `self-hosted`, `Windows` and `X64` itself;
   `whp` is the one the workflow asks for. Run `config.cmd` in an elevated
   PowerShell, since installing the service needs it. The service then
   runs as `ghrunner`, not as you.
5. **Turn it on:** Settings > Secrets and variables > Actions > Variables >
   New repository variable `WHP_RUNNER` = `on`. Then use Actions > WHP bench
   > Run workflow once to check it.
6. **Turn it off** at any time: set `WHP_RUNNER` to `off`, or stop the
   service (`Stop-Service "actions.runner.*"`). Remove it completely with
   `.\config.cmd remove --token TOKEN` from the same page.

Notes:

- A run starts one small VM (512 MB, no disk, no network) for under a
  minute. The `concurrency` group keeps it to one run at a time. It does
  not touch the stable instance, the test-bench folders or
  `vslop_mgr.py`.
- Each run does a fresh checkout into `_work`. Nothing from a run is
  kept but the uploaded log.
- If the machine runs the bench's manager or the stable instance, CI's VM
  runs next to them. Set `WHP_RUNNER` to `off` while a long manual test
  needs the whole machine.
