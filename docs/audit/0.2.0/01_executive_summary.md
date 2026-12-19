# 01 — Executive summary

VirtualSlop at commit `dafe81f` (v0.2.0) was audited with a deep, manual, line-by-line review of the
host process attack surface: device emulators driven by a malicious guest (the primary threat — a VM
escape equals host code execution with the user's rights), parsers of untrusted files (disk images,
snapshots, `.vbox`, configs), network listeners (control port, VNC, serial-TCP, gdbstub, USB/IP),
the Windows VM manager and service, and the CI/release supply chain. Every previously documented
finding (SEC-001…SEC-013 and follow-ups) was re-verified as fixed at this commit (see
[06](06_prior_fixes.md)).

## Finding counts

| Severity | Count | IDs |
|---|---|---|
| Critical | 0 | — |
| High | 2 | AUD-01, AUD-02 |
| Medium | 5 | AUD-03, AUD-04, AUD-05, AUD-06, AUD-07 |
| Low | 13 | AUD-08 … AUD-20 |
| Info | 5 | AUD-21 … AUD-25 |

## Headline risks

- **AUD-01 (High, CWE-416 use-after-free):** in USB passthrough (`-usbdev`), the receiver thread reads
  USB/IP server data into a transfer buffer *after dropping the lock*; a hostile USB/IP server can
  complete that URB via `RET_UNLINK`/`RET_SUBMIT` timing so the vCPU thread frees the buffer
  mid-read — a heap UAF **write** with server-controlled bytes (up to 4 MB per TD). Plaintext TCP,
  so a LAN MitM qualifies as attacker. `src/dev/usb_pass.c:377-391`, `dev_xhci.c:613`.
- **AUD-02 (High, CWE-22/200 arbitrary file read):** a malicious VM folder (differencing `.vdi` +
  `snapshots.cfg`) can name **any absolute host path** (e.g. `~/.ssh/id_rsa`) as a `raw` base image
  matched by UUID; vslop opens it and the guest reads it as disk sectors. `disk_vdi.c:447-462`,
  `disk_snap.c:49-58,480-492`.
- **AUD-03 (Medium):** the write-side twin — snapshot ops and `.vbox` import open/chmod/merge
  arbitrary absolute paths outside the VM folder.
- **AUD-06 (Medium, supply chain):** Windows release binaries are currently **unsigned** (the signing
  job in `release-build.yml` is a stub that fails if enabled, and packaging proceeds when it is
  skipped). Mitigated by SHA256SUMS + Sigstore build provenance + draft-only releases + a query-only
  updater, but Authenticode should be in place before publishing.
- **AUD-04/05 (Medium, DoS):** virtio-fs and virtio-gpu lack the per-doorbell work budgets that
  virtio-blk/e1000e/AHCI already have — a malicious guest can stall all vCPU threads with one MMIO
  write (~1 GB of host I/O for virtio-fs; up to ~64 GB of memcpy per kick for virtio-gpu).

## Overall posture

The core is in **good shape for a 0.2.0**: all 13 previously reported guest-escape-class bugs
(SEC-001…013) are fixed and verified, every DMA path funnels through one wrap-safe guest-physical
accessor, parsers are fail-closed and fuzzed, listeners default to loopback with random 128-bit
tokens compared in constant time, the process sandbox is always on, and CI is disciplined
(SHA-pinned actions, `permissions: {}`, hash-pinned third-party downloads, reproducible builds).
No guest-escape memory-corruption bug was found in the device emulators at this commit. The realistic
residual risks are (a) **malicious VM folders/files** (AUD-02/03), (b) the **opt-in USB/IP path**
(AUD-01), (c) **resource-exhaustion DoS** where budgets are missing (AUD-04/05/08), and (d)
release **signing** (AUD-06).

## Release recommendation

**Conditional go.** Ship 0.2.0 with the existing "do not run guests you don't trust" warning, but
preferably after fixing AUD-01, AUD-02, AUD-03 (all have small, local fixes — see
[09](09_recommendations.md)) and either wiring signing (AUD-06) or documenting `sha256sum -c` /
`gh attestation verify` as the required verification step. Details in [09](09_recommendations.md).
