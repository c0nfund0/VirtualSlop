# 09 — Recommendations and remediation priorities

## Before publishing the v0.2.0 release (recommended)

1. **AUD-01** — fix the USB/IP UAF (bounce buffer under the lock, or defer free until
   `done && !rx_active`). Small, local change in `usb_pass.c`/`dev_xhci.c`. Alternatively gate
   `-usbdev` behind an explicit "I trust this USB/IP server" warning until fixed.
2. **AUD-02 / AUD-03** — confine all cfg/`.vbox`-resolved paths to the VM folder (realpath prefix
   check) and require UUID matches to be true ancestors in the cfg chain. These are the realistic
   "malicious VM folder" attacks for a VM tool; both fixes are small and localized in `src/disk/`.
3. **AUD-06** — wire code signing into `release-build.yml` before publishing, or state in the release
   notes and README that users must verify `SHA256SUMS` / `gh attestation verify` (the updater itself
   is already structurally safe: query-only).
4. **AUD-07** — call `vm_dir_private()` in `scan_library()` and `vm_start()` so pre-existing/shared
   VM folders are re-protected.

## Short term (0.2.x)

5. **AUD-04 / AUD-05 / AUD-08** — add per-kick budgets to virtio-fs, virtio-gpu, virtio-net using the
   existing `vblk_poll`/`e1k` pattern; add a test asserting "one doorbell ≤ N bytes of work" (would have
   caught all three).
6. **AUD-09…AUD-20** — hardening/robustness items from [05](05_findings_low_info.md); each has a
   one-line fix suggestion there. Priority: AUD-13 (symlink-following `NAME.new`), AUD-10/12
   (listener exposure), AUD-16 (token leak), AUD-18 (terminal injection in CLI output).

## Process suggestions

7. Keep `SECURITY.md` as the running log and add AUD-01…25 to it; the audit folder
   (`docs/audit/0.2.0/`) can be committed alongside so the next review starts from
   `dafe81f595affee5a0d006ca67687c65daa2b901`.
8. Add fuzz targets for the two new surfaces if not already covered: the USB/IP *reply* path with a
   racing `RET_UNLINK` (concurrency fuzz, like `race_ahci.c`), and a `snapshots.cfg` + differencing
   VDI corpus asserting that no resolved path escapes the VM folder.
9. Re-run this audit on the release tag commit (0.2.0) once the pre-release fixes land; the delta
   from `dafe81f` should be reviewed the same way.

## Positive notes to preserve

Keep the always-on sandbox, the loopback+token listener defaults, the single `gpa_ptr()` choke point,
the read-once parsing pattern, the wrap-safe arithmetic convention, the query-only updater, and the
SHA-pinned/hash-pinned CI. They are the reason the prior SEC-001…013 class stayed fixed.
