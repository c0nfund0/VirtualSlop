# What the 0.2.0 audit teaches the build process

From AUD-01…AUD-25 and the fixes on `feature/audit-listeners`
(docs/audit/0.2.0/fixes-listeners.md). Goal: catch this class of finding in CI
and code review, not in an audit.

## Patterns the findings shared

1. **Same threat, different policy in sibling code.** `-vnc` refused a
   non-loopback bind without a password (AUD-09's serial did not); `rec_create`
   used `O_EXCL` while `host_save_file` followed `NAME.new` symlinks (AUD-13);
   VNC fell back to clock bytes when the RNG failed (AUD-21). Each was correct
   in one place and missing in the twin place.
2. **TOCTOU from resolving twice.** `vslop_mgr.py resolve()` checked one
   realpath and returned another (AUD-19).
3. **Untrusted file/guest data printed to the host terminal raw.** snapshots.cfg
   names/notes with UTF-8 C1 controls reached `vslop -snapshot list` output
   (AUD-18).
4. **Unbounded numeric input** (`-m` near 2^44, AUD-14) and **unbounded per-kick
   work** where the budget pattern existed but wasn't applied (AUD-04/05/08).
5. **Concurrency invariants that lived only in a comment** — and one comment was
   wrong (AUD-01: "nothing else completes a sent URB while this thread lives").

## New test cases to add to `make test`

- **Listener matrix test** (new `tests/test_listeners.sh`): start vslop with
  every listener option in every mode (`-control`, `-serial`, `-vnc`, `-usbdev`,
  `vslop_mgr.py`) and assert programmatically: default bind is 127.0.0.1 (or a
  user-only pipe); non-loopback without a token/password is *refused* (not
  warned); the token is never echoed. Any new listener option must be added here
  in the same commit.
- **No-follow write test** (generalize the AUD-13 test out of test_tpm.sh): for
  every path the host writes (`host_save_file`, `rec_create`, pid/log files,
  snapshots.cfg, local sockets), plant `NAME.new` symlinks / reparse points in a
  temp dir and assert the write never follows them and the target is intact.
- **Terminal-output filter test** (generalize AUD-18): any string read from a
  cfg/vdi/snapshot/guest source and printed must pass term_filter — assert on
  `-snapshot list` and every other CLI/manager print path with a C1/OSC seed.
- **Numeric-option bounds test**: every numeric option gets a huge-value case
  (ULLONG_MAX, 2^44, 2^64−1) asserting refusal, in test_options.c.
- **Per-doorbell budget test**: for every device with a kick/notify path, one
  MMIO write must do at most N bytes of work (the AUD-04/05/08 class). Assert
  for virtio-blk/fs/gpu/net, e1000e, AHCI, xHCI in their existing unit tests.
- **Fuzz seeds**: add corpus entries to `fuzz_snaptree`/`fuzz_vdi` with absolute
  paths, C1 escapes and huge sizes (the AUD-02/12/18 shapes); `fuzz_config` with
  C1-in-UTF-8 values.
- **Rate-limit behavior test**: with `ctl_force_remote`, drive wrong tokens over a
  real socket and assert the block (extends test_control_net.sh).

## Code-review tasks (add to docs/REVIEW_PLAN.md as a standing checklist)

For every PR, the reviewer answers, with file:line:

1. Does this open a socket/pipe? Default bind? Token/password rule? Refusal
   (not warning) for the unsafe combination? Per-source rate limit if off-loopback?
2. Does this write a host file? Random or exclusive temp name, no symlink/reparse
   following, atomic rename, owner-only mode?
3. Does any untrusted string (file/guest) reach a terminal or log unfiltered?
4. Is any path resolved more than once, or checked-then-re-resolved? Resolve
   once, use the checked value.
5. Every guest/file-controlled number: bounded and overflow-tested?
6. Every guest-driven loop/kick: bounded work budget?
7. New thread sharing a buffer: who owns it, which lock, is the invariant
   comment true (check the race, not the comment)? TSan covers it in `make test`.
8. No `die()`/`exit()` on guest or file input; fail closed (AUD-21, SEC-009).

## Agent guidelines (AGENTS.md / docs/CODING.md additions)

- **Default-deny listeners**: 127.0.0.1 or a user-only pipe unless the owner asks;
  every control-type port needs a constant-time-compared token; the unsafe
  combination is refused at parse time, never warned about at start.
- **One resolution rule**: paths are resolved once, checked, and the checked
  value is what is used.
- **Safe-write rule**: all host file writes go through the atomic no-follow
  helper (`host_save_file` pattern); never invent a second temp-name scheme.
- **Terminal rule**: untrusted text printed to the host terminal goes through
  `term_filter()`.
- **Fail closed**: RNG/crypto/parse failures close or refuse, never fall back to
  weaker material.
- **Budgets**: every guest-driven path has a documented budget (bytes, connections,
  work per kick) and a test asserting it.
- **Tests must fail before and pass after** a security fix (the audit's fixes all
  did this; keep it).
- **Self-audit before pushing**: an agent changing a listener, a file write, a
  parser of untrusted input, or a threaded path runs the checklist above on
  its own diff and says so in the commit message.

## CI / build-process changes

- Extend `tools/check_hardening.py` / `tests/test_hardening.sh` into a small
  "audit-lint" that greps new code for the anti-patterns the audit found:
  `open(` without `O_NOFOLLOW`/`O_EXCL` on new paths, `CREATE_ALWAYS`,
  `realpath` called twice in one function, `printf` of cfg/guest strings without
  `term_filter`, `fprintf(stderr, ...)` instead of `vlog()`, `die(` in `src/dev/`
  reachable from guest input. Run it on the diff in CI (linux-tests.yml) and fail
  with file:line.
- Add the listener-matrix and no-follow-write tests above to the default
  `make test` set (they are cheap, no hypervisor needed).
- Keep SECURITY.md as the running log: every finding gets an entry when found
  (with owner) and a "fixed in <hash>" line when fixed — SEC-013's open item
  (AUD-13) sat open for days because nothing tracked it.
- Periodically re-run a scoped audit (like this one) on the surfaces that
  changed since the last one; `make test-changed` already tells you what moved.
