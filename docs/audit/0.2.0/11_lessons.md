# Lessons from the 0.2.0 audit, and what changes

The 0.2.0 audit's 25 findings came from six recurring patterns. For each
pattern below: the rule for whoever writes the code, the automatic check that
enforces it, and the review question.

## The six patterns

| # | Pattern | Findings | Rule |
|---|---|---|---|
| P1 | **Sibling-policy drift**: a safe policy existed in one place but was not copied to its sibling | AUD-09 (serial warned where VNC refused), AUD-13 (`host_save_file` followed links where `rec_create` did not), AUD-21 (VNC fell back to clock bytes when the RNG failed), AUD-10, AUD-11 | One shared helper per policy: listener setup, safe file write, random bytes. A second copy is a bug. |
| P2 | **Unbounded work or values from outside** | AUD-04/05/08 (work per doorbell), AUD-14 (`-m`), AUD-20 (`.vbox` scan bytes) | Every loop driven by a guest has a byte/count budget with continuation. Every number from the command line or a file has a min and max. |
| P3 | **A path found in a file treated like a path the user typed**, and paths resolved twice | AUD-02, AUD-03, AUD-15 (paths found next to a disk), AUD-19 (realpath twice) | A path read from a file is confined to its folder unless the user named it, through the one confinement helper. Resolve once and use exactly what was checked. |
| P4 | **Thread invariants that lived only in a comment**, and one comment was wrong | AUD-01, AUD-17 | Memory shared between threads is written only under the lock or by its single owner. An ownership comment must be backed by a race test. |
| P5 | **Untrusted text to the terminal**, and fail-open | AUD-18, AUD-21 | All file- or guest-sourced text goes through `term_filter`. On an error, refuse; never continue with a weaker fallback. |
| P6 | **Trust in the environment**: pins, permissions, peers | AUD-06, AUD-07, AUD-16, AUD-20 (EDK2 tag) | Pin downloads by hash or commit. Re-apply permissions before trusting a folder. Verify the peer before sending a secret. |

## 1. Guidelines for agents (docs/CODING.md "Security rules" + AGENTS.md checklist)

The rules from the table above, written as short do/don't rules with one good
example each from the 0.2.0 fixes:
- listeners deny by default;
- one path resolution;
- one safe-write helper;
- terminal filter;
- fail closed;
- budgets everywhere;
- no `die()` on guest input;
- fail-before/pass-after regression tests.

AGENTS.md gets a short **"before you commit"** self-audit: read your own diff
against the 8 review questions (section 4), and name the attacker for each new
input.

Each new feature gets a **threat note** in its docs section: who can attack it,
what it trusts, and what limits it.

## 2. New tests in `make test` (most need no hypervisor)

| Test | Pattern | What it asserts |
|---|---|---|
| **Listener matrix** (control, serial tcp, VNC, gdb via control, agent) | P1 | In every mode: loopback/user-only bind by default; a token or password is required off loopback (refused, not warned); no token echo; rate limit on real sockets (`ctl_force_remote`); fail closed when the RNG fails. |
| **No-follow writes** | P1 | For every host file write (TPM state, UEFI vars, snapshots, captures, `vm.cfg`, manager files), plant `NAME.new` and the target as symlinks; nothing is followed. Generalizes the AUD-13 test. |
| **Generic work budget** | P2 | For every device in `machine_devs[]` with a doorbell: fill the queue with maximum-size requests, ring once, assert ≤ N bytes of work, and that the rest completes from the poll. A new device is covered by being in the table. |
| **Numeric bounds** (`test_options.c`) | P2 | Every numeric option: 0, -1, its max, max+1, 2^32, 2^44, 2^64-1. Each is refused cleanly or accepted. The options table itself must give every numeric option a min and max. |
| **Path confinement** | P3 | Fuzz invariant "no resolved path leaves the VM folder" in the `vdi`, `vbox` and `snaptree` targets, with seeds shaped like AUD-02, AUD-12 and AUD-18. |
| **Race tests** | P4 | Race harnesses like `race_ahci.c` for USB/IP, the NAT sender thread and the TPM worker; ThreadSanitizer on `test_usb_pass`. |
| **Terminal output** | P5 | Every CLI and manager print of file-sourced text (snapshot list, `vslop list/show`, import notes) fed C1/OSC/CSI seeds; the output contains none. |

## 3. CI

- **audit-lint**: extend `tools/check_hardening.py` into a diff-scoped lint
  that fails linux-tests with `file:line` on:
  - `open(...O_CREAT` without `O_EXCL|O_NOFOLLOW`, or `CREATE_ALWAYS`, outside the safe-write helper;
  - `realpath` called twice on one value;
  - `printf`/`vlog` of file-sourced strings without `term_filter`;
  - `die()` in guest-reachable code (`src/dev`, `src/bios`, `src/net`);
  - a `git clone`/`curl`/`wget` in `tools/` or workflows without a pinned commit or hash.

  Exceptions are listed in the script, each with its reason.
- **CodeQL** for C on GitHub: free for public repositories; use-after-free,
  path traversal and unbounded-loop queries. It runs next to the fuzzers.
- The guest tests kept out of `make test` keep running in CI as now.

## 4. Review (docs/REVIEW_PLAN.md: a standing 8-question checklist)

For every change to guest-facing code, listeners or file parsing:
1. **Listener safety**: does a new or changed listener use the shared policy (loopback, token, rate limit)?
2. **Safe writes**: is every new file write done by the safe-write helper?
3. **Terminal filtering**: does every untrusted string printed go through `term_filter`?
4. **Single resolution**: is a path resolved once, confined if it came from a file, and used exactly as checked?
5. **Numeric bounds**: does every new number from outside have a min and max, with checked arithmetic?
6. **Work budgets**: is every guest-driven loop bounded per doorbell, with continuation?
7. **Thread invariants**: is every ownership comment true, and backed by a race test?
8. **Guest input**: can the guest reach a `die()`, an unbounded allocation or a fail-open path?

## 5. Process

- **Cross-model audit before each release.** The 0.2.0 audit was done by a
  different AI model than the one that wrote the code, and it found what earlier
  reviews missed. Keep each audit in `docs/audit/<version>/`, and re-audit the
  fix delta.
- **SECURITY.md as a tracked open-items list.** A short table at the top: every
  open item, its owner and its target release. SEC-013's last item sat open for
  days because nothing owned it. A release checklist step: no open High/Medium
  item without the owner's written acceptance.

## Order of work (after the 0.2.1 push)

1. **Cheap, quick:**
   - the guidelines and checklist (1);
   - the review questions (4);
   - the SECURITY.md open-items table (5);
   - audit-lint (3);
   - CodeQL.
2. **Tests:**
   - the listener matrix and the no-follow writes;
   - numeric bounds and terminal output;
   - the generic work budget;
   - the fuzz invariants and seeds;
   - the race tests.
