<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# CI: what runs where, and the self-hosted WHP runner

## What runs where

| Workflow / job | Runner | What it runs |
|---|---|---|
| `linux-tests.yml` make-test (4 jobs) | GitHub `ubuntu-24.04` with KVM | `make` (Linux and MinGW builds), all of `make test` split four ways by `tools/test_shard.py` (balanced by `tests/test_times.txt`; each job times its tests into the `test-times-N` artifact and lists its slowest) (with `CONTROL_WINE`, `GDB_WINE`, `TPM_WINE`, `VIRTIOFS_WINE` = 1 under `xvfb-run`), plus the guest tests kept out of `make test`: `test_linux_boot.sh`, `test_iso_boot.sh`, `test_net.sh` (e1000e and virtio), `test_virtiofs_linux.sh`. The step summary lists every SKIP. |
| `linux-tests.yml` sanitizers | `ubuntu-24.04` with KVM | `build/vslop` itself built with ASan + UBSan, booting real guests (bootdemo, Linux, ISO, snapshots, AHCI, USB, SMBIOS, UEFI flash, power button, disk safety, guest tools disc, virtio GPU, virtio-fs, network). |
| `linux-tests.yml` windows-native | GitHub `windows-2025` | The MinGW test programs from make-test, run natively: `test_config.exe`, `test_virtiofs.exe` (on NTFS), `test_tpm.exe`, `test_attach_win.exe`, `test_close_win.exe`, `vslop-manager.exe --selftest`. |
| `codeql-gate.yml` | GitHub `ubuntu-24.04` | After every push to `bootstrap`: waits for GitHub's CodeQL default setup (C/C++, Python, Rust, Actions) to analyse the commit, then fails on any open Critical or High alert (`tools/codeql_gate.sh`; Medium and lower are warnings in the summary). Alerts are fixed, or dismissed with a reason with the owner's OK. Pull requests: the branch ruleset "Require code scanning results" (High or higher), set by the owner. |
| `windows-build.yml` | `windows-2025` | `build.bat` with MSVC (the `vslop-windows` artifact) and with MinGW, and `vslop-agent.exe`. |
| `fuzz.yml` | `ubuntu-24.04` | libFuzzer with ASan + UBSan, one job per target: 60 s on each push/PR, 5 min nightly, any length by hand. |
| `release.yml` | `ubuntu-24.04`, `windows-2025` (via `release-build.yml`) | A `vX.Y.Z`/`vX.Y.Z-rcN` tag push, or Run workflow with a tag name: checks the tag against `src/version.h`, builds every release file from clean checkouts, attests them, makes a **draft** release (docs/RELEASING.md). |
| `dev-build.yml` | the same | After "Linux tests" and "Windows build" both pass on a push to `bootstrap` (`workflow_run`; pull requests and forks are refused by its gate): the same build, published as the "Development build" pre-release (tag `dev`). |
| `whp-bench.yml` | **owner's machine** (self-hosted, labels `self-hosted, windows, whp`) | `build.bat`, then `tests/whp_smoke.py`: bootdemo on real WHP through the control port. Off until set up (below). |

Every test in `make test` runs on every push. The fuzz reproducers in
`tests/fuzz/repro/` and the seed corpora run there too
(`tests/test_fuzz_repro.sh`, plain gcc + ASan/UBSan, no clang needed).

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
