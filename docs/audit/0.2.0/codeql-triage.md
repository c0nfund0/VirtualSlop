# CodeQL triage (2026-12-19)

GitHub code scanning (default setup: c-cpp, python, rust, actions) had 51
open alerts on 2026-12-19, all from the analysis of commit `3554bf9` (the
0.2.0 audit fixes; the only later change before this triage, `4f2a276`,
touched `docs/status.js` alone). Every alert was judged against the code
at `4f2a276`, not against the alert text. Nothing on GitHub was changed by
this triage; the dismissals are for the owner to approve.

## Summary

| Verdict | Count | Alerts |
|---|---|---|
| REAL, fixed here | 2 | 35, 63 |
| FALSE-POSITIVE | 25 | 1, 18, 19, 22, 24, 25, 27, 29, 30, 36, 37, 42, 43, 51-62 |
| WONTFIX | 3 | 45, 46, 47 |
| Test code only (dismiss as "used in tests") | 21 | 2, 6, 7, 8, 10, 11, 12, 13, 14, 20, 21, 31, 32, 33, 34, 44, 48, 49, 50, 64, 65 |
| FIXED-ALREADY | 0 | none: the analysed commit `3554bf9` already had the 0.2.0 audit fixes |

- **The three critical alerts are false positives.** 24/29 (use-after-free,
  double-free in `vdi_level()`): `used` is freed just before `die()`, which
  never returns in vslop (`exit()`/`ExitProcess()`) nor in any test or fuzz
  harness except one that only counted calls (`tests/test_sandbox.c`).
  CodeQL could not know that: `die()` was not declared noreturn. It now is
  (`NORETURN` in `src/core/base.h`; `vslop_exit()` in `src/vslop.c` too),
  and `test_sandbox.c`'s stub now fails the test and exits instead of
  returning, so the next analysis should close both. 22 (memset of 792
  bytes into 4) is `memset(&att, 0, sizeof att)` on the whole `att`
  struct, whose first member is an `int`.
- **The actions alerts are false positives.** `release-build.yml` restores
  and writes no cache at all ("From source, no cache"); it is only called
  (`workflow_call`) by `release.yml` (a tag push or Run workflow, both
  write access only, with the commit checked to be on `bootstrap`) and by
  `dev-build.yml` (gated to a `push` to `bootstrap` of this repository and
  bootstrap's current tip). `inputs.ref` is therefore always a commit
  already merged into `bootstrap`, never pull request code. Its jobs have
  `contents: read` and `persist-credentials: false`. Pull requests run
  only `linux-tests.yml`, `windows-build.yml` and `fuzz.yml` (plain
  `pull_request`, read-only token, caches scoped to the PR's merge ref),
  and nothing a release restores comes from there. No workflow change was
  needed.
- **Real ones, both small, fixed with this triage:** CQL-35 (the guest
  agent's `--clip file:` test backend wrote the host's clipboard through a
  fixed `.tmp` name with the default mode, following links) and CQL-63
  (`hds_set_readonly()` stat + chmod by name). See SECURITY.md, section
  "The 0.2.0 audit".

## All alerts

| # | Rule | Location | Verdict | Reason or fix |
|---|---|---|---|---|
| 24 | cpp/double-free (critical) | src/disk/disk_vdi.c:191 | FALSE-POSITIVE | `free(used); die(...)` at line 181: `die()` never returns; now declared `NORETURN` (base.h) so CodeQL sees it |
| 29 | cpp/use-after-free (critical) | src/disk/disk_vdi.c:183 | FALSE-POSITIVE | same path as 24 |
| 22 | cpp/overflow-buffer (critical) | tests/test_attach_win.c:110 | FALSE-POSITIVE | `memset(&att, 0, sizeof att)` clears the whole static struct `att` (src/attach_win.h); CodeQL took `&att` as its first `int` member |
| 51-58 | actions/cache-poisoning/poisonable-step | .github/workflows/release-build.yml:74, 79, 87, 104, 109, 112, 153, 213 | FALSE-POSITIVE | release-build.yml uses no cache; `inputs.ref` is always a `bootstrap` commit chosen by release.yml/dev-build.yml (write access, checked on bootstrap); jobs have `contents: read`, no credentials persisted |
| 59, 60, 62 | actions/untrusted-checkout/medium | .github/workflows/release-build.yml:56, 141, 203 | FALSE-POSITIVE | same: the checked-out ref is a `bootstrap` commit, never pull-request code; the workflow has only `workflow_call` |
| 61 | actions/untrusted-checkout/medium | .github/workflows/dev-build.yml:88 | FALSE-POSITIVE | `workflow_run` checkout of `needs.gate.outputs.sha`, which the gate allows only for a `push` to `bootstrap` of this repository that is bootstrap's current tip (dev-build.yml lines 31-67) |
| 35 | cpp/world-writable-file-creation | tools/guest-agent/vslop-agent.c:873 | REAL (CQL-35, Low) | host clipboard written via `fopen(PATH.tmp)`: 0666-umask, follows links; now `unlink` + `open(O_CREAT\|O_EXCL\|O_NOFOLLOW, 0600)`; test_agent_linux.py checks `-rw-------` |
| 63 | cpp/toctou-race-condition | src/host/host_posix.c:306 | REAL (CQL-63, Info) | `hds_set_readonly()`: stat then chmod by name; now `open` + `fstat` + `fchmod`; covered by test_disk_snap.sh / test_disk_snap_linux.sh |
| 25 | cpp/world-writable-file-creation | src/dev/dev_display.c:227 | FALSE-POSITIVE | a screenshot PNG at a path the user names; an ordinary output file, the user's umask decides who reads it (as for any program) |
| 43 | cpp/world-writable-file-creation | src/host/host_audio.c:235 | FALSE-POSITIVE | `-audio wav:FILE`: an ordinary output file the user names; umask applies |
| 27 | cpp/path-injection | src/disk/disk_vdi.c:328 | FALSE-POSITIVE | the path is `$VBOX_USER_HOME`/`$HOME` + `VirtualBox.xml`: the user's own environment, as trusted as the command line; opened read-only |
| 42 | cpp/path-injection | src/disk/disk_vdi.c:344 | FALSE-POSITIVE | same path as 27 |
| 30 | cpp/path-injection | tools/guest-agent/vslop-agent.c:206 | FALSE-POSITIVE | the paths come from `vslop-agent send` over a socket made 0700/umask 077 and checked with `SO_PEERCRED` to be the agent's own user: files that user can read anyway; the host never names a guest file to read; only regular files are sent |
| 36 | cpp/integer-multiplication-cast-to-long | src/dev/dev_ahci.c:234 | FALSE-POSITIVE | the flagged `AHCI_CHUNK / ssz * ssz` rounds 4 MiB down to a sector multiple: never above 4 MiB, cannot overflow 32 bits; the other product is already `(uint64_t)cnt * ssz` |
| 46 | cpp/weak-cryptographic-algorithm | src/ctl/vnc.c:247 | WONTFIX | DES is what RFB "VNC authentication" (RFC 6143 7.2.2) requires; documented as weak in docs/USAGE.md "VNC" (loopback by default, SSH tunnel advised; AUD-10, AUD-21) |
| 47 | cpp/weak-cryptographic-algorithm | tests/test_vnc.c:54 | WONTFIX | the test of that DES against known vectors |
| 45 | py/weak-cryptographic-algorithm | tests/test_vnc_linux.py:45 | WONTFIX | the test viewer's side of the same RFB authentication |
| 1 | py/overly-permissive-file | tools/vslop_mgr.py:1057 | FALSE-POSITIVE | a vslop build stored for running: 0755 (executable, readable, writable only by the owner) is intended |
| 18 | py/overly-permissive-file | tools/make_guest_tools.py:114 | FALSE-POSITIVE | the extracted public driver tree going onto the guest tools ISO: 0755 folders are intended |
| 19 | py/overly-permissive-file | tools/make_guest_tools.py:121 | FALSE-POSITIVE | same tree: 0644 files are intended |
| 37 | py/overly-permissive-file | tools/make_guest_tools.py:213 | FALSE-POSITIVE | the guest agent binary on the ISO: must be executable (0755) |
| 6, 7 | cpp/world-writable-file-creation | tests/test_config.c:252, 220 | used in tests | test fixtures under build/ |
| 8 | cpp/world-writable-file-creation | tests/test_control.c:298 | used in tests | test output (a PNG) |
| 10 | cpp/world-writable-file-creation | tests/fuzz/fuzz_virtiofs.c:129 | used in tests | fuzz fixture |
| 11 | cpp/world-writable-file-creation | tests/test_gdb.c:233 | used in tests | test output (target XML) |
| 12, 13 | cpp/world-writable-file-creation | tests/test_virtiofs.c:1137, 50 | used in tests | test share contents |
| 20 | cpp/world-writable-file-creation | tests/test_smbios.c:77 | used in tests | table dumps for dmidecode |
| 21 | cpp/world-writable-file-creation | tests/test_fw_vars.c:105 | used in tests | test fixture |
| 31 | cpp/world-writable-file-creation | tests/fuzz/fuzz_agent.c:146 | used in tests | fuzz fixture |
| 32 | cpp/world-writable-file-creation | tests/test_agent.c:560 | used in tests | test fixture |
| 33, 34 | cpp/world-writable-file-creation | tests/test_disk_guard.c:118, 89 | used in tests | test images |
| 44 | cpp/world-writable-file-creation | tests/test_vmwin_win.c:72 | used in tests | test screenshot (BMP) |
| 65 | cpp/world-writable-file-creation | tests/test_vmlib.c:25 | used in tests | test fixture |
| 2 | cpp/toctou-race-condition | tests/test_virtiofs.c:667 | used in tests | the symlink-escape test sets up its own files |
| 64 | cpp/toctou-race-condition | tests/test_disk_snap.c:121 | used in tests | the test's stub of `hds_set_readonly()` on its own files |
| 14 | cpp/missing-check-scanf | tests/test_gdb.c:314 | used in tests | parses hex the stub itself sent; a wrong value fails the CHECK that follows |
| 48, 49, 50 | cpp/missing-check-scanf | tests/test_vnc.c:77 | used in tests | parses the test's own constant DES vectors |

## Dismissal reasons

For GitHub's "Dismiss alert" (reason, then the comment to paste):

- **false positive**: 22, 24, 29, 25, 43, 27, 42, 30, 36, 1, 18, 19, 37,
  51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62. Comment: the "Reason or
  fix" cell above (24/29 should close by themselves at the next analysis,
  now that `die()` is declared noreturn; dismiss only if they do not).
- **won't fix**: 45, 46, 47. Comment: "DES is required by RFB VNC
  authentication (RFC 6143 7.2.2); VNC is loopback-only by default and
  documented as weak."
- **used in tests**: 2, 6, 7, 8, 10, 11, 12, 13, 14, 20, 21, 31, 32, 33,
  34, 44, 48, 49, 50, 64, 65.
- **Not to dismiss**: 35 and 63 (fixed; they close when CodeQL analyses
  the fix).
