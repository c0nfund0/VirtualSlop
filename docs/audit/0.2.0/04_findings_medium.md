# 04 — Findings: Medium severity

## AUD-03 — Medium — Unconfined registry/cfg paths: arbitrary-path write, chmod and merge outside the VM folder

- **CWE:** CWE-22 (write side of AUD-02); **attacker:** malicious VM folder (`.vbox` or
  `vm.cfg` + `snapshots.cfg`).
- **Locations:** `src/disk/disk_vdi.c:59-63` (`vdi_is_abs` deliberately accepts absolute paths),
  `disk_vdi.c:694-708` (top image reopened **for writing**), `src/disk/disk_snap.c:49-58`
  (`dsnap_resolve`), `src/disk/disk_snap_ops.c:162-172` (`ds_lock` opens the top path exclusively for
  writing), `:534` (`set_readonly(p,1)`), `:606-610` (`set_readonly(pi,0)` + `vdi_merge`),
  `src/host/host_posix.c:283-288` (`hds_set_readonly` = stat+chmod on any path).
- **Impact:** running any `-snapshot` op on a malicious folder opens an arbitrary absolute path for
  writing (exclusive lock → DoS), merges host data into it, and toggles its permission bits
  (chmod +w/−w on arbitrary files). Booting a malicious `.vbox` uses its `location` as a
  read-write disk. Also yields a file-existence/UUID oracle on arbitrary paths. Note
  `ds_delete_file` (`disk_snap_ops.c:248-251`) already confines *deletion* — the other ops lack the
  equivalent.
- **Fix:** same confinement as AUD-02 — resolve registry/cfg paths only inside the VM folder
  (opt-in escape hatch), applied in `vdi_vb_path`, the ops' `dsnap_resolve` callers, `ds_lock`,
  `set_readonly`, `vdi_merge` targets.

## AUD-04 — Medium — virtio-fs has no per-doorbell work budget (guest → host DoS under the device lock)

- **CWE:** CWE-400; **attacker:** malicious guest with the virtio-fs driver.
- **Locations:** `src/dev/dev_virtiofs.c:965-973` (`vfs_notify` loops `VFS_QSIZE` = 1024 requests,
  each served synchronously under `LOCK()`), `:938-939` (request ≤ 1 MB), `:701/:718` (READ/WRITE up
  to `VFS_MAX_IO` = 1 MB of host I/O), `:833-838` (readdir seek rewinds to entry 0),
  `src/host/host_fs_posix.c:300-304` (one `fstatat` per READDIRPLUS entry, ~7,000 per MB).
- **Impact:** one MMIO doorbell can drive ~1 GB of host disk I/O and millions of syscalls, stalling
  every vCPU thread and the UI/control port; repeatable indefinitely.
- **Fix:** add a per-kick byte/count budget with a `more` flag serviced from a poll, mirroring
  `vblk_poll` (`dev_virtio_blk.c:248,283-302`, 32 MB cap); cap the readdir seek walk or make the
  cookie an opaque host offset.

## AUD-05 — Medium — virtio-gpu has no per-doorbell byte budget (guest → host DoS under the lock)

- **CWE:** CWE-400; **attacker:** malicious guest with the virtio-gpu driver.
- **Locations:** `src/dev/dev_virtio_gpu.c:339-352` (`vgpu_notify` loops `VGPU_QSIZE` = 256 commands
  under `LOCK()`), `:170-188` (`TRANSFER_TO_HOST_2D` copies a whole resource, ≤ `VGPU_MEM_BUDGET`
  256 MB, per command; rect math itself is correct 64-bit).
- **Impact:** 256 commands × up to 256 MB of memcpy ≈ up to ~64 GB of copying per single doorbell —
  a multi-second host stall, repeatable. Memory-safe; availability only.
- **Fix:** per-kick byte budget with continuation (same pattern as AUD-04); optionally cap
  `h*row` per transfer.

## AUD-06 — Medium — Windows release binaries are unsigned (signing step is a stub)

- **CWE:** CWE-494 (supply chain); **locations:** `.github/workflows/release-build.yml:181-193`
  (`sign:` job: `if: vars.SIGNING == …` then `echo "::error::…no signing step exists yet"; exit 1`;
  `package:` proceeds when `sign` is `skipped`).
- **Impact:** every `vslop-*-windows-x64*.zip` currently ships without an Authenticode signature. A
  user fetching the zip from a mirror or a MITM'd plain-HTTP page has no signature to verify.
  Mitigations that do exist: `SHA256SUMS`, Sigstore build-provenance attestations, draft-only release
  with human review, reproducible packaging, and — structurally — the manager **never downloads or
  installs anything** (update check is query-only over verified TLS to `api.github.com`), so the
  update channel cannot be turned into a trojan installer.
- **Fix:** wire the signing service (SignPath / Azure Artifact Signing / OV cert) into the `sign`
  job before publishing v0.2.0; optionally have the manager warn when the `vslop.exe` beside it is
  unsigned; document `sha256sum -c SHA256SUMS` / `gh attestation verify` as the required check until then.

## AUD-07 — Medium — VM library folders are not re-ACL'd on scan/list/start (local information disclosure / option injection)

- **CWE:** CWE-732 (incorrect permission assignment); **attacker:** another local user on a shared
  or ACL-less library location.
- **Locations:** `src/manager_win.c:303-315` (`vm_dir_private`, called only at `:312` vm_save, `:999`
  create, `:1934` import, `:2304` ic_import) — **not** in `scan_library()` (`:331`), `list_refresh()`
  (`:423`), or `vm_start()` (`:630`). The code comment says it is done "once for a folder from an
  older manager", but that only happens incidentally via `vm_save()`.
- **Impact:** if the library sits where other users can read/write (the code's own threat note names
  `D:\VMs`): (a) another user reads `vm.cfg` → obtains the `-control` token (full control of the VM if
  a TCP control port is configured); (b) if they can write `manager.cfg`, they set
  `extra = -share x=C:\Users\<owner>` (only `-config`/`-create` are blocked, `manager_core.h`
  `mgr_extra_ok`) — the VM then runs **as the owner** with a share into the owner's folder.
- **Fix:** call `vm_dir_private(dir)` best-effort for every VM folder in `scan_library()` (ignore on
  FAT) and again in `vm_start()` before spawning.
