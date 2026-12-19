# 07 — Secure design decisions observed (what is done well)

These are the decisions that materially reduce the attack surface and should be preserved:

1. **Single DMA choke point.** Every guest-physical→host-pointer translation goes through
   `gpa_ptr()`/`gpa_low()`/`gpa_read()` (`src/core/guest_mem.h`, `guest_mem.c`) with the wrap-safe
   `a <= size && n <= size - a` form. No device does raw `ram + gpa` arithmetic. This is what closes
   the whole SEC-001/002 class.
2. **Read-once-into-local parsing.** Descriptors, AHCI command tables/PRDTs, virtqueues, FUSE
   requests, e1000e RX descriptors are copied once into a local/staging buffer and only the copy is
   parsed — eliminating the double-read TOCTOU class (SEC-005).
3. **Wrap-safe arithmetic convention.** Range checks are written as `lba > nsec || cnt > nsec - lba`
   (subtraction form that cannot wrap), and sizes/offsets are computed in `uint64_t` even where the
   field is 32-bit.
4. **Fail-closed parsers.** Malformed guest input → drop/reset/`DEVICE_NEEDS_RESET`, never `die()` in
   device paths (SEC-009 policy); unknown network message types close the session; oversized anything is
   rejected before allocation.
5. **Per-kick work budgets where it matters most** — virtio-blk 32 MB with `vblk_poll` continuation,
   e1000e 4 MB, AHCI 64 MB with an async worker + generation counters, TPM worker with atomics —
   the established pattern that AUD-04/05/08 should be extended with.
6. **Bounded rings with power-of-two masks and explicit caps** — virtqueue chain walks bounded
   (length, count, indirect descriptors refused), xHCI link hops ≤ 8, used-ring indices masked;
   even snapshot-restored non-power-of-two sizes stay in bounds.
7. **Loopback-by-default listeners with real authentication.** Control port: random 128-bit token,
   constant-time compare, 10 s auth window, token never logged. VNC: non-loopback requires
   `,password=FILE` (hard refusal). Local pipes: 0600 socket in a 0700 dir, `SO_PEERCRED`,
   first-instance + reject-remote on Windows. gdbstub reachable only behind the control token.
8. **Default-deny guest networking.** `-net user` defaults to `nohost` (SEC-011): no route to host
   loopback/private ranges/cloud-metadata; DNS only via the NAT's 10.0.2.3 → host resolver; IP
   fragments dropped outright (no reassembly); ISNs from the OS CSPRNG; NAT connection/memory/fd
   budgets.
9. **Always-on process sandbox.** Linux: seccomp allow-list (no `PROT_EXEC` mmap, KVM-only ioctls,
   AF_INET sockets only) + Landlock + NNP, applied to all threads, SIGSYS handler minimal; Windows:
   job object (kill-on-close, no children), 6 mitigation policies (incl. no dynamic code), all
   privileges removed. Disabling it is refused (`-sandbox` → die).
10. **Host-side file discipline in the hot paths.** Agent file transfer and virtio-fs: one validated
    path component at a time, `..`/separators/reserved names rejected, `O_NOFOLLOW`/`O_PATH` +
    post-open `S_ISREG`, `O_EXCL` partial files, `RENAME_NOREPLACE`, SYMLINK/LINK → EPERM, strict
    UTF-8, clipboard capped at 1 MiB, snapshot names are bare names only (`snap_name_ok`).
11. **Constant-time secrets handling.** Control/VNC/manager tokens compared in constant time; tokens
    never printed when user-supplied, masked in logs (`token *`); VNC DES compare constant-time.
12. **Query-only update channel.** The manager never downloads or installs anything; the check is
    HTTPS-only to `api.github.com` with TLS ≥ 1.2, **no** `SECURITY_FLAG_IGNORE_*`, autologon off,
    reply size-capped, strict JSON parser, release notes sanitized against control/bidi chars, and
    the browser-opened URL pinned to the repo's own release pages. No rollback below current version.
13. **Disciplined CI/release pipeline.** All actions SHA-pinned with tag comments; `permissions: {}`
    with per-job least privilege; no `pull_request_target`; `persist-credentials: false`; tag names
    regex-validated and cross-checked against `src/version.h`; releases are **drafts** for human
    review; reproducible packaging (`SOURCE_DATE_EPOCH`); hardening flags verified
    (`check_hardening.py`); third-party downloads hash-pinned (`third_party.lock`, `guest-tools.lock`,
    fetch scripts refuse on mismatch; `bsdtar` without `-P` + tree check refusing links).
14. **Fuzzing and race testing in-repo.** 18 libFuzzer targets (VDI, snapshots, snaptree, config,
    control, VNC, gdb, agent, usbip, virtio-*, pflash, hda, update JSON, vslop) plus `race_ahci.c`,
    all run in CI (`fuzz.yml`).
15. **Atomic, ACL-preserving saves on Windows.** `X.new` + `MoveFileExW` with protected DACLs kept
    across saves (`win_acl.h`); service install validates SIDs before SDDL interpolation and refuses
    write grants under system paths; attach pipes use first-instance + reject-remote + owner DACL.
16. **Resource budgets everywhere else.** `fd_budget` wrap-safe; NAT buffer budget 256 MB with 64-bit
    accounting; overlay capped at 4 GiB; disk reserve respected before merges; E9h debugcon capped.
