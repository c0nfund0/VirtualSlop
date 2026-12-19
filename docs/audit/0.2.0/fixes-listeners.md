# Fixes for the 0.2.0 audit — listeners and small hardening (AUD-09 … AUD-22)

Branch `feature/audit-listeners`, started from the v0.2.0 tag commit
`3e10c180a05757940a5e0e889c02dbbf56cbfb8b`. One commit per finding; each has a
regression test that fails on the pre-fix code and passes after. Findings owned by
other agents (AUD-01/02/03/04/05/07/08/15/16/17/20) are not touched here.

Base commit: `3e10c18`. Result (this branch tip): see `git log` — 10 fix commits.

| ID | Confirmed | Fix | Test | Result |
|---|---|---|---|---|
| AUD-09 | yes (`serial_tcp.c` warned only) | non-loopback `-serial tcp:` without `,token=` refused at parse time, as `-vnc` does | tests/test_control.c (refusal cases) | PASS; fails before |
| AUD-10 | yes (`vnc.c` offered security type None) | passwordless `-vnc` refused while `-net user,host` is on; warning on passwordless loopback; docs/USAGE.md documents the loopback exposure | tests/test_vnc.c `vnc_pw_required()` cases | PASS |
| AUD-11 | yes (`control.c` serial accept, 10 s window, ~5 guesses/s) | non-loopback listener: 3 s unauth window, ≤64 unauth connections/60 s, 8 wrong tokens per source in 60 s → 60 s block; new `host_peer_addr()` in both host layers | tests/test_control.c `test_ratelimit()`; tests/test_control_net.sh over real sockets | PASS |
| AUD-12 | yes (`vslop_ctl.py` `startswith("127.")`) | gdb-proxy takes a literal IP only, `ipaddress.ip_address(h).is_loopback` required | tests/test_gdb.sh refusal block | PASS; old code reached bind() with `127.evil.com` (verified) |
| AUD-13 | yes (`NAME.new` + `O_TRUNC`/`CREATE_ALWAYS`) | random `NAME.xxxxxxxx.new`, `O_CREAT\|O_EXCL\|O_NOFOLLOW` (POSIX) / `CREATE_NEW` + `FILE_FLAG_OPEN_REPARSE_POINT` (Windows), then rename | tests/test_tpm.sh: planted `state.new -> victim` symlink, real KVM run | PASS; old code fails that run |
| AUD-14 | yes (`mb << 20` wraps near 2^44) | `-m` refused above `RAM_MB_MAX` (2^24 MB = 16 TiB); `ram_set_mb` clamps at the same bound | tests/test_options.c (`-m` 16 TiB accepted; +1, 2^44, overflow die) | PASS; fails before |
| AUD-18 | yes (C1 U+009B passed lexer + print) | cfg-sourced strings in `snapshot list`/delete output go through `term_filter()` | tests/test_disk_snap.sh: note with C2 9B — output has neither the C1 nor lost text | PASS; fails before |
| AUD-19 | yes (double realpath) | `resolve()` returns the checked `norm(p)` | tests/test_mgr.py: a 2nd resolution of the checked path reports an escape; old code returns it | PASS (178 cases); fails before |
| AUD-21 | yes (clock fallback) | `host_random()` failure closes the VNC connection | tests/test_vnc.c with `stub_random_fail` knob | PASS; fails before |
| AUD-22 | yes (trap accepted from any mode) | shared `machine_bios_trap_ok()` in machine.c: built-in BIOS only (no `-bios`/`-kernel`) and real mode (CR0.PE=0); both platforms call it | tests/test_control.c `test_bios_trap_gate()`; tests/test_bootdemo.sh on KVM still boots | PASS |

## What ran

- `make` — Linux and MinGW (`vslop.exe`, `vslop-manager.exe`) builds, no warnings.
- Per-finding: tests/test_options.sh, test_control.sh, test_control_net.sh,
  test_vnc.sh, test_gdb.sh (incl. stock gdb through gdb-proxy), test_tpm.sh
  (incl. a real KVM boot with `-tpm`), test_disk_snap.sh, test_mgr.sh,
  test_bootdemo.sh (KVM) — all PASS on the branch tip.
- `make test-changed` selects the full suite (base/machine are escalation
  files); the full `make test` (88 commands, KVM guests, Wine, fuzz repros)
  ran on the branch tip: **PASS, exit 0** (2026-12-19, this machine with
  /dev/kvm). CI on the pushed branch runs the same suite again.

## Not tested here

- `src/vslop.c` (Windows/WHP) changes (AUD-13 Windows half, AUD-22 WHP call
  site) are compile-checked with MinGW only — no Windows host in this
  environment. On the bench: boot a Windows 11 or OVMF guest with `-vnc`
  passwordless + `-net user,host` (must refuse), and confirm BIOS boot and
  `-bios` boot still work (trap gating).
- The rate limiter's wall-clock behavior (AUD-11) is unit-tested with the stub
  clock; a real-network soak was not run.
