# 08 — Code quality assessment

## Strengths

- **Consistent, intent-revealing naming and "why" comments** (`gpa_low`, `vio_bad`, `vfs_name_ok`);
  error policy is uniform: refuse-and-close in network/device paths, `die()` only at start-up.
- **Single choke points** for the hardest problems: guest-memory translation, config lexing
  (`cfg_lex` shared by vm.cfg/manager.cfg/snapshots.cfg with UTF-8 validation and caps), the
  `.vbox` parser (no DOCTYPE/external entities, depth/item/attr caps), token comparison.
- **Testability is designed in:** 18 fuzz targets with seeds/corpus, a race harness for AHCI,
  per-device unit tests, self-tests embedded in the manager (`--selftest`) and update parser, CI
  sharding with per-test timing (`tools/test_shard.py`), hardening-flag checks (`check_hardening.py`).
- **Build hardening:** `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2`, link hardening probed with
  `-Werror`; MSVC `/sdl` (a recent fix in history).
- **Small, justified FFI:** the Rust pflash boundary is 5 functions with documented single-owner
  contracts and compile-time layout asserts against C `offsetof`.
- **Docs match code:** `SECURITY.md` is an unusually honest running security log; `AGENTS.md`/
  `docs/STATE.md` track what has actually run where.

## Issues worth fixing (beyond the security findings)

1. **Load-bearing single-session invariants held only by comments.** Static buffers in
   `ctl_cmd_*`, `gdb m/M`, `xhci_control` (`static uint8_t buf[65536]`), `net_poll_one`'s static
   arrays, and `vslop_kvm.c` `term_draw`'s 80 KB static buffer are safe only because the control
   server is serial / the device lock serialises callers. A second concurrent control connection
   would make them racy. Keep the invariant, but assert it (or make the buffers per-connection).
2. **Wrong invariant comment survived review** — `usb_pass.c:377-379` claims no one else completes a
   sent URB while the receiver thread lives; that is exactly AUD-01. Comments describing concurrency
   invariants deserve the same scrutiny as the code.
3. **Duplicated parsers that must agree:** three near-identical "extract `file=` from a `-drive`
   value" parsers (`drives.c`, `vslop_config.c` CFG_DRIVE, `disk_snap_ops.c` `ds_vm_load`); duplicated
   big-endian helpers in `usbip.c` vs `net_user.c`; manager/vmlib duplication (`child_env` ≈
   `vlw_env`, `ctl_pipe_ask` ≈ `vlw_ctl`, pidfile writes). Drift risk — AUD-02/03 are precisely where
   the lookup strategies weren't cross-validated.
4. **Inconsistent temp-file discipline:** `rec_create`/`vlp_spawn` use `O_EXCL`/`O_NOFOLLOW`/
   `CREATE_NEW`; `host_save_file` uses `NAME.new` + `O_TRUNC`/`CREATE_ALWAYS` (AUD-13). Unify.
5. **Dead preprocessor scaffolding** left in `net_user.c:11-22`, `dev_virtio_net.c:29-33`,
   `dev_e1000e.c:19-23` (empty `#ifndef` blocks); `debug_on()` substring matching (`VSLOP_DEBUG=stat`
   also enables `stat2`); `mgr_parse_control` silently ignores malformed values; `ds_norm` compares
   paths syntactically (sound for `ds_delete_file`, but it is what allowed AUD-02's absolute paths).
6. **Silent degradation points:** sandbox path cap drops rules past 48 paths with a one-line note
   (AUD-23); VNC version parser silently degrades to RFB 3.3; BIOS int13 packet check `chk(pk,16)`
   while up to `pk+0x17` is read (fails safe, but the honest check is 24).
7. **Minor robustness:** `term_draw` 80 KB static buffer sized by an unwritten bound; int10 cursor
   bytes from the BDA index VRAM unclamped (harmless today); ATAPI `nsec` truncated to u32 for
   >2 TB images (false-reject only).

Overall the code reads like it was written with security as a first-class requirement; the issues
above are maintainability nits, and the two things to watch are the concurrency-invariant comments
and parser duplication.
