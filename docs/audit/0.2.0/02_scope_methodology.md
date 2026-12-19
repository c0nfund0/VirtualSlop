# 02 — Scope, threat model, methodology, limitations

## Scope

In scope (host-side code of the released product plus its build/release pipeline):

- `src/` — the `vslop` hypervisor process and the `vslop-manager` Windows GUI/service:
  BIOS (`src/bios/`), core VM machinery (`src/core/`), guest-driven devices (`src/dev/`:
  virtio-*, AHCI/ATA, e1000e, xHCI + USB passthrough, VGA/display, fw_cfg, pflash/UEFI vars,
  TPM), disk image parsers (`src/disk/`: VDI, differencing images, VirtualBox `.vbox`, snapshot
  registry `snapshots.cfg`, disk guard), control plane (`src/ctl/`: control socket, guest agent
  file-transfer/clipboard, VNC, gdbstub, serial-TCP), NAT (`src/net/`), host integration
  (`src/host/`: sandbox, filesystem backends for virtio-fs, recording/screenshot encoders),
  Windows manager (`src/manager_*.h`, `manager_win.c`, `service_win.h`, `win_acl.h`, attach viewer),
  KVM/WHP front-ends (`vslop_kvm.c`, `vslop.c`), Rust FFI (`src/rust/`).
- `tools/` — `vslop_mgr.py` (test-bench instance manager with a TCP control port), `vslop_ctl.py`,
  `vslop_mgrctl.py`, release tooling (`release_tool.py`, `release/`, `fetch_*.sh`,
  `build_ovmf.sh`, `build_mingw_tpm.sh`, `third_party.lock`, `guest-tools.lock`).
- `.github/workflows/` — all 7 workflows (linux-tests, windows-build, fuzz, dev-build, whp-bench,
  release-build, release).
- `tests/` — including the 18 libFuzzer targets and the AHCI race harness.

Out of scope: guest operating systems, the website (`docs/*.html` rendering), third-party code
itself (libtpms, OpenSSL, SDL2, EDK2 — only how they are fetched/pinned/built was reviewed),
and physical hardware.

## Threat model

1. **Malicious guest** (untrusted OS inside the VM) attacking the host process via MMIO/PIO, DMA
   structures, virtqueues, BIOS traps, network packets through the NAT, USB/IP, virtio-fs paths.
   A successful escape = host code execution with the user's privileges.
2. **Malicious files** opened by the host user: `.vdi`/differencing chains, `snapshots.cfg`,
   `.vbox`, `vm.cfg`/`manager.cfg`, snapshot files, recorded captures.
3. **Remote/local peers** on listening sockets: control port, VNC, serial-TCP, gdbstub,
   USB/IP server port, `vslop_mgr.py` port, and the update-check HTTPS endpoint.
4. **Supply chain**: CI workflows, third-party downloads, release artifacts, update channel.

## Methodology

- Full manual review organized in six parallel tracks (disk parsers & configs; control plane &
  Python tools; NAT & USB/IP & xHCI; virtio + PCI devices; manager & update & CI; BIOS/core/sandbox/
  host integration), with every reported line re-read and verified by the lead reviewer.
- Re-verification of **all** prior findings documented in `SECURITY.md` (SEC-001…013, NEW-*, R3-*,
  WP-*) against the pinned commit, including confirming the `security/*` fix branches are merged.
- Arithmetic auditing: every guest-controlled 32/64-bit value traced for overflow/wrap before use as
  a size/offset; all GPA→host translations checked against the single `gpa_ptr()` choke point.
- Threading review: lock discipline in device paths, the USB/IP sender/receiver threads, AHCI/TPM
  worker threads, control/VNC server threads.
- Static only: no dynamic exploitation was performed; the Windows/WHP paths were reviewed statically
  (no Windows host with WHP was available in the review environment).

## Limitations

- Point-in-time review of one commit (`dafe81f`); later commits are not covered.
- AI-assisted review: thorough but not a formal proof; fuzzing coverage exists in-repo
  (`tests/fuzz/`, run in CI) and complements this audit.
- The Windows Hypervisor Platform path (`vslop.c`) could not be executed here; its findings are from
  static analysis.
- Performance/timing claims (e.g. DoS magnitudes) are worst-case estimates from code, not measured.
