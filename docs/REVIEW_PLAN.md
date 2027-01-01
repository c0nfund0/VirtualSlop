# Review checklist, and the plan from the external review

Section 0 is the standing checklist: authors run it on their own diff
before committing (AGENTS.md rule 11), the reviewer on every change
docs/REVIEW_POLICY.md covers. Sections 1-6 are the plan made from the external code review of
2026-12-18, kept as a record of what was decided and done.

## 0. Standing review checklist

For every change to guest-facing code, listeners, file parsing or host file
writes. First name the attacker for each new input (docs/CODING.md 2: the
guest, files the user opens, network peers), then answer:

1. **Listener safety:** does a new or changed listener follow the shared
   policy (loopback by default, token or password required off loopback
   and refused without one, rate limit, token never sent back)? (CODING 2.8)
2. **Safe writes:** is every new host file write done by `host_save_file()`,
   with no second copy of its logic? (CODING 2.9)
3. **Terminal filtering:** does every string from a file, the guest or a
   peer that is printed go through `term_filter()`? (CODING 2.10)
4. **Single resolution:** is each path resolved once, confined with
   `dsnap_path_inside()` if it came from a file, and used exactly as
   checked? (CODING 2.7)
5. **Numeric bounds:** does every new number from outside have a min and a
   max, with checked arithmetic (no overflow in `addr + len`, no shift by
   32 or more, no signed/unsigned mix-up in a bound)? (CODING 2.3)
6. **Work budgets:** is every guest-driven loop bounded, with a per-doorbell
   budget and continuation from the poll, and every host resource a guest
   can cause (allocations, files, sockets, threads) capped? (CODING 2.4,
   2.5)
7. **Thread invariants:** is every ownership comment true, and backed by a
   race test? (CODING 3.1)
8. **Guest input:** can the guest reach a `die()`, an unbounded allocation
   or a fail-open path? (CODING 2.6, 2.11)
9. **Both engines:** does the feature work with the native engine and with
   `-engine hcs`? If not on one of them, does `engine_caps()`
   (`src/core/engine.c`) say why, and is its docs/ENGINES.md row filled? A
   guest-side feature goes through the one guest tools package and the
   agent protocol, on both transports.

Also, where it applies:
- (a) **Guest memory** only through `src/core/guest_mem.h`, each guest
  structure read once into a copy (CODING 2.1, 2.2).
- (b) **State machines:** a hostile order of register writes (reset in the
  middle of a transfer, a ring address changed while running, an index past
  the ring size) leaves the device in a defined state.
- (c) **Tests:** a test that fails before a security fix (CODING 2.14), a
  unit test with hostile input, the fuzz target updated and its reproducers
  clean (CODING 7.3); a new feature's threat note (CODING 2.13).
- (d) **Workflows, CI and downloads:** no new secrets exposure, actions and
  downloads pinned by commit or hash, no `pull_request_target` with a
  checkout of the fork's code, no self-hosted runner for pull requests from
  forks.

# Plan from the external code review (2026-12-18)

Source: "VirtualSlop code review", a claude.ai artifact owned by the owner
(slug ac81bd8d-9b3c-4227-bd23-ecad730f6cce), written against `bootstrap`
9a8fd71 (before the module split). Checked here against 81b5f41 (local
`bootstrap` with feature/modules, disk-safety, close-dialog and
guest-agent merged). The review's paths are pre-split: `src/net_user.h`
is now `src/net/net_user.c` + `.h`, `src/dev_x.h` is `src/dev/dev_x.c`,
`vslop_core.h`'s BIOS is `src/bios/*.c`, and so on.

This is a plan only; no code has changed. "Checked" in a row means the
claim was verified in the 81b5f41 code (or by running a test, where
said).

Priorities: **P0** security or data loss, do now; **P1** soon; **P2**
later; **P3** optional or rejected. Effort: **S** under a day, **M** a
few days, **L** a week or more.

## 1. Context the review does not weigh

- **What vslop is for.** A VirtualBox replacement on the owner's Windows
  machine for the owner's own guests (AGENTS.md "Goal"). Hostile guests
  are Stage S, not today's use. The review agrees ("fine as a personal
  VirtualBox replacement for guests you trust"), so its security items
  are ranked here by what they mean for *that* use: a compromised or
  misbehaving guest of the owner's reaching the host or another VM.
- **The bench depends on 10.0.2.2.** The owner's development VM (the
  "stable" instance, `-hda D:\VirtualVM\DEV\DEV.vbox`, plain `-net user`)
  runs inside vslop and reaches the host's `tools/vslop_mgr.py` at
  10.0.2.2:5599, and the test instances' control and serial ports at
  10.0.2.2:PORT (`tools/vslop_mgrctl.py`, `vslop_ctl.py`,
  `vslop_serial.py`). The manager already forces `-net user,nohost` on
  every instance it starts (`tools/vslop_mgr.py` `check_value`, `-net`),
  so test guests cannot reach any of this; only the stable instance does.
  Any "nohost by default" or "control off TCP" change must keep one
  explicit way for that one VM to reach the manager.
- **vslop-manager.exe** (the owner's VM window) also talks to each VM's
  control port over TCP (Reset, Shut down). A transport change touches it.
- **Agents may not edit `.github/workflows/`** without an explicit task
  (AGENTS.md rule 10). The CI items below need the owner's go-ahead.
- **New since the review:** the guest agent (`-agent`, `src/ctl/agent.c`,
  virtio-serial, file transfer both ways), disk safety
  (`src/disk/disk_guard.c`), the close dialog/tray. The review did not
  see them; SECURITY.md has its own sections for the first two. They
  should be in the next review's scope.

## 2. All items

Status: **valid** (still true at 81b5f41), **fixed**, **partly**,
**disputed**, **n/a**.

### 2.1 The review's "six fixes"

| ID | Finding | Status | Pri | Eff | Module(s) / files | Depends |
|---|---|---|---|---|---|---|
| F1 | Make `-net user,nohost` the default | valid (checked: `net_option()` in `src/net/net_user.c` sets `nohost = 0` unless given; SEC-011 "default unchanged"). Conflict: the stable instance needs the host; see A1 | **P0** | S | `src/net/net_user.c`, `net_nohost.*`, `-net` help in `src/vslop.c`/`src/vslop_kvm.c`, `tools/vslop_mgr.py`, README, owner's DEV command line | owner Q1 |
| F2 | Move control, serial, manager off TCP (pipes / AF_UNIX with owner-only ACL) | **partly fixed (WP-F, 2026-12-19: `-control pipe:`, `-serial pipe:`, vslop-manager on the pipe; relay open; vslop_mgr.py stays on TCP - the guest reaches it only that way - but with a source allowlist and connection/upload limits, 2026-12-19)**. valid. Conflict: the bench reaches all three from a guest. Proposed: keep TCP but reachable only from the opted-in VM (F1), add pipe/AF_UNIX listeners alongside, later a manager relay so control/serial need no guest-reachable port | P1 (pipes) / P2 (relay) | L | `src/ctl/control.c`, `serial_tcp.c`, `src/host/host_win.c`, `host_posix.c`, `tools/vslop_mgr*.py`, `vslop_ctl.py`, `vslop_serial.py`, `src/manager_win.c` | F1 |
| F3 | Run all of `make test` + fuzz reproducers in CI under ASan/UBSan | valid (checked: 34 of the 49 scripts in `make test` are not in `linux-tests.yml`; none of the 9 files in `tests/fuzz/repro/` runs anywhere, against CODING.md 7.3) | P1 | M | `.github/workflows/linux-tests.yml`, `Makefile` (`test`), new `tests/test_fuzz_repro.sh` | owner OK for workflows |
| F4 | Hardened release builds (stack protector, FORTIFY, RELRO/now, CFG, CET) | valid (checked: Makefile `-O2 -std=gnu11 -Wall -Wextra`; build.bat `cl /O2 /W3`, `gcc -O2 -Wall`; CODING.md 6 asks for them, backlog item 1 open) | P1 | S | `Makefile` (CFLAGS/LDFLAGS lines), `build.bat` | - |
| F5 | libtpms 0.9.6 has CVE-2025-49133 (guest-reachable); bump, pin, checksum | valid (checked: `tools/build_mingw_tpm.sh` `LIBTPMS=0.9.6`, `OPENSSL=3.0.15`, `curl` without checksum). The Windows TPM build is what runs Windows 11 on the bench. Linux build uses Ubuntu's 0.9.3-0ubuntu1.22.04.x; confirm its changelog carries the fix | **P0** | S | `tools/build_mingw_tpm.sh` | - |
| F6 | Sandbox the VMM process (restricted token/AppContainer + job object; seccomp + Landlock) | **done in part (WP-H, 2026-12-19):** the process sandbox, always on (no option since 2026-12-19, owner's decision): Linux no_new_privs + Landlock + seccomp allow-list; Windows job object + mitigation policies + privileges removed. Not done: AppContainer/restricted token (needs a WHP experiment) | P2 | L | `src/vslop.c`, `src/vslop_kvm.c`, new `src/host/sandbox_win.c` / `sandbox_posix.c` | F2 (sockets/pipes opened first), WP-G |

### 2.2 Security table

| ID | Finding | Status | Pri | Eff | Module(s) / files | Depends |
|---|---|---|---|---|---|---|
| S1 | Guests reach unauthenticated host services through 10.0.2.2: `-serial tcp:` (no token), `vslop_ctl.py gdb-proxy` (no token) | **fixed (WP-F, 2026-12-19: serial `,token=` and `pipe:`, gdb-proxy loopback only + Windows warning, gdb-stdio the documented default)**. valid (checked: `src/ctl/serial_tcp.h` header "No token"; `gdb_proxy()` binds 127.0.0.1 with no check of the peer). Already SEC-011 and R3-9 (open). Mostly closed by F1; on the bench gdb-proxy runs inside the dev VM (its own loopback), so only host-side use is exposed | P0 via F1; P1 for the rest | S | `src/net/*` (F1); `tools/vslop_ctl.py` (gdb-proxy: warn, document `gdb-stdio` as the safe form); `serial_tcp.c` (optional `,token=` / pipe) | F1 |
| S2 | Instance manager is an upload-and-run service on 127.0.0.1:5599; `list` echoes every VM's control token | **token echo fixed (WP-F, 2026-12-19: `list` shows `token *`, `token NAME`); hardened (2026-12-19): `--allow` source allowlist (default loopback + listen address, refused before reading), login deadline 10 s, per-line 600 s, `--max-input-kb`, `--max-clients`, uploads 2 at once / rate floor / `--max-builds-mb` / `--min-free-mb`, token compared over SHA-256 digests, refusals logged without tokens (SECURITY.md "The instance manager")**. partly: instances it starts are already nohost (cannot reach it); the stable instance can, by design (SECURITY.md "The instance manager"). `list` token echo: valid (checked `cmd_list()`), low impact since a manager-token holder can already run code. Not shipped: `windows-build.yml` uploads only `vslop.exe` + `bootdemo.img` | P1 (with F1: only the opted-in VM reaches it); token echo P2 | S | `tools/vslop_mgr.py` | F1 |
| S3 | = F5 (libtpms CVE, OpenSSL 3.0.15) | valid | **P0** | S | `tools/build_mingw_tpm.sh` | - |
| S4 | No sandbox in interactive mode | = F6; **done in part (WP-H)**: on in every mode, except the Linux SDL window (no_new_privs only) | P2 | L | see F6 | - |
| S5 | NAT has no cap on host sockets (TCP connects, one UDP socket per source port); fd and host ephemeral port exhaustion | valid (checked: `net_user.h` "How many connections: no fixed number"; only a 256 MB buffer budget). Conflicts with CODING.md 2.5 | P1 | M | `src/net/net_user.c`/`.h`, `tests/test_net_thread.c` or new unit test | - |
| S6 | NAT reaches the host's LAN (RFC 1918), link-local 169.254/16 (cloud metadata) | valid (checked: `nu_host_addr()` refuses only 10.0.2.0/24, 127/8, 0, 224+). For a home desktop the LAN reach is a feature (printers, NAS); make it an option `restrict=lan` and the manager's default for test instances | P2 | S | `src/net/net_nohost.c` (or a new `net_policy.c`), `net_user.c`, `tools/vslop_mgr.py` | WP-A |
| S7 | = F4 (unhardened builds) | valid | P1 | S | Makefile, build.bat | - |
| S8 | Supply chain: unchecked downloads, apt-taken deps, Actions pinned by tag | valid (checked: `fetch_libtpms.sh`, `fetch_sdl2.sh` use `apt-get download` unpinned; `actions/checkout@v4`, `ilammy/msvc-dev-cmd@v1`, `upload-artifact@v4`). CODING.md 8 + backlog 8 already require it. Guest tools disc is already pinned+hashed (`tools/guest-tools.lock`) | P1 | S | `tools/build_mingw_tpm.sh`, `tools/fetch_*.sh`, `.github/workflows/*` | owner OK for workflows |
| S9 | Control token printed to stderr, ends in `console.log`; plain text in `vm.cfg` | **partly fixed (WP-F, 2026-12-19: a given token is not printed; the manager uses a tokenless owner-only pipe; `vm.cfg` access list done 2026-12-19: vslop-manager makes each VM's folder owner-only - SYSTEM, Administrators, the user; grants on the folder itself kept - `src/host/win_acl.h`; compiled and the list checked in memory under Wine, which keeps no access lists; never run on Windows)**. valid (checked: `control.c` prints "listening on ..., token %s" always; `manager_core.h` writes `control = PORT,token=T`). Do not print a token the owner gave; owner-only DACL on the VM folder files | P2 | S | `src/ctl/control.c`, `src/manager_core.h`/`manager_win.c` | - |
| S10 | Unhandled exit reasons `die()`, killing control too | **fixed** (2026-12-19, WP-G): a "crashed" state; see WP-G below. Was: `vslop.c` `default: die("Unhandled exit reason...")` x2, `vslop_kvm.c` x2 + internal error. SEC-009 fixed | P2 | M | `src/vslop.c`, `src/vslop_kvm.c`, `src/ctl/control.c` (a "crashed" state) | - |
| S11 | Manager `CreateProcessW(..., TRUE, ...)` inherits every inheritable handle | **fixed (WP-F, 2026-12-19: `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`)**. valid (checked `manager_win.c` 613, 754) | P2 | S | `src/manager_win.c` | - |
| S12 | Non-Linux rename TOCTOU in `host_fs_posix.c` | n/a mostly: vslop's POSIX host is Linux only, where `renameat2(RENAME_NOREPLACE)` is used; the fallback runs only on ENOSYS/EINVAL (old kernel or a file system without it). Document | P3 | S | `src/host/host_fs_posix.c` comment | - |

### 2.3 Device by device

| ID | Finding | Status | Pri | Eff | Files | Depends |
|---|---|---|---|---|---|---|
| D1 | Virtqueue core: no issues | agree; since then ring indexes are read in one access (96ce44b) | - | - | - | - |
| D2 | virtio-fs: no descriptor budget (4096 handles x 8 shares) | **done (WP-J, 2026-12-19):** `src/core/fd_budget.c`, one budget for virtio-fs and the NAT. Was partly: `hfs_root_open()` raises RLIMIT_NOFILE to 8192 on Linux; 8 x 4096 still exceeds it, and the NAT shares the same pool. Windows has no small handle limit | P2 | S | `src/dev/dev_virtiofs.c`/`.h` (one budget across shares), `src/net/net_user.c` (S5) | S5 |
| D3 | virtio-fs: no write quota | **done (WP-J):** `-share TAG=DIR,reserve=MB` (ENOSPC below the floor). Was valid; disk_guard's `-disk-reserve` protects only disk images, not shares. Document; optional per-share floor reusing `host_free_space()` | P2 | S | `src/dev/dev_virtiofs.c`, README | - |
| D4 | virtio-fs on Windows: case-sensitive node table vs NTFS | **done for ASCII (WP-J):** names folded where the host ignores case. Was valid (not re-run); low impact | P3 | M | `src/dev/dev_virtiofs.c`, `src/host/host_fs_win.c` | - |
| D5 | `test_readdir` depends on directory order | valid (checked: the listing has no trailing `|`, so `"|f00|"` fails when f00 comes last; passed here on this ext4 run, 762/762) | P1 | S | `tests/test_virtiofs.c` | - |
| D6 | virtio-net accepts `gso_size` 9+ (thousands of segments under the lock) | valid (checked: `vnet_segment()` refuses only `mss <= 8`; e1000e uses `mss < 64`) | P1 | S | `src/dev/dev_virtio_net.c`, `tests/test_virtio_net.c` | - |
| D7 | virtio-gpu: accounting counts k entries, allocates n | **done (WP-J):** shrunk to k. Was valid (not re-checked), cosmetic | P3 | S | `src/dev/dev_virtio_gpu.c` | - |
| D8 | `vgpu_render()` converts up to 256 MB under the device lock on the UI thread | valid (checked: LOCK() held across the pixel loop) | P2 | S | `src/dev/dev_virtio_gpu.c` | - |
| D9 | NAT: unbounded sockets, LAN reach | = S5, S6 | - | - | - | - |
| D10 | NAT ISNs from an LCG seeded by the clock | valid (checked `net_user.c` 702) | P2 | S | `src/net/net_user.c` | - |
| D11 | README sentence: guest traffic leaves as the host's IP | valid | P2 | S | README.md | - |
| D12 | e1000e TSO: `tucss + 13 >= hdrlen` reads flags past the header (inside the buffer) | valid (checked: check is `hl < tucss + 8`) | P2 | S | `src/dev/dev_e1000e.c` | - |
| D13 | xHCI: only Address Device checks a zero DCBAA entry; others write contexts at GPA 0 | valid (checked: `cmd_address()` has `if (!out)`; `cmd_configure`, `cmd_evaluate`, Stop/Reset EP, Set TR Deq, Reset Device do not). Guest-only damage | P1 | S | `src/dev/dev_xhci.c`, `tests/test_xhci.c` | - |
| D14 | AHCI: one PxCI write runs up to 32 x 64 MB synchronously under the lock | **done (WP-J):** 4 MB inline per write, the rest on a worker that lets go of the lock every 4 MB. Was valid (SEC-006 family). The disk-safety work holds a failed write but runs successful ones inline | P2 | M | `src/dev/dev_ahci.c` | worker-thread design |
| D15 | AHCI: 1 MB static `tcopy` relies on the global lock | **done (WP-J):** per-port buffers. Was valid; per-port buffer | P3 | S | `src/dev/dev_ahci.c` | D14 |
| D16 | IDE: SRST / EXECUTE DEVICE DIAGNOSTIC change `sel` without clearing a pending DMA | partly (checked: SRST now clears `dma` only when a write is held, disk-safety; EXECUTE DIAGNOSTIC `case 0x90` sets `sel = 0` and leaves `dma`). Safe through `disk_rw()`'s check, wrong model | P1 | S | `src/dev/dev_ata.c`, `tests/` (fuzz repro) | - |
| D17 | `disk_rw_do()` computes `n = cnt * ssz` in 32 bits, trusts callers | valid (checked `src/bios/bios_disk.c`); add the bound in `disk_rw_do()` itself | P1 | S | `src/bios/bios_disk.c` | - |
| D18 | PCI: 40h-FFh writable on every function, incl. capability headers | valid (checked: `pci_fn_new()` sets `wmask` 0xFF for 40h-FFh; `pci_add_msi()`/`pci_add_msix()` only add bits, never clear the id/next/size bytes) | P2 | S | `src/dev/dev_pci.c` | - |
| D19 | **MP table overflows into the RSDP** with `-smp 2+` (built-in BIOS / `-kernel`) | valid (checked: table at F0E10h is 212 + 20 x CPUs bytes; 252 at 2 CPUs ends at F0F0Ch; `acpi_tables_write()` writes the RSDP at F0F00h *after* `mp_table_write()` in `machine_reset()`, so the MP checksum breaks. From 15 CPUs it also passes the `gpa_fixed(…, 0x1F0)` range and from ~15 CPUs reaches the SMBIOS 3.0 entry point at F1000h) | P1 | S | `src/dev/dev_ioapic.c`, maybe `src/dev/dev_acpi.c` constants | - |
| D20 | I/O APIC ID = `g_ncpu` (up to 64) but the ID register keeps 4 bits | valid (checked: reset sets `ioa.id = g_ncpu`, write masks `& 0x0F`); matters only above 15 CPUs | P2 | S | `src/dev/dev_ioapic.c`, `dev_acpi.c` (MADT) | D19 |
| D21 | fw_cfg `fw_off` wraps after 4 GB | agree: harmless; **done anyway (WP-J):** saturates | P3 | - | - | - |
| D22 | TPM: libtpms is the real surface | = F5 | - | - | - | - |
| D23 | TPM commands (RSA keygen) under the device lock | **done (WP-J):** worker thread, START busy until the response. Was valid, SEC-006 open | P2 | M | `src/dev/dev_tpm.c` | - |
| D24 | TPM state file: owner-only DACL on Windows; README says it is as sensitive as the disk | **done (2026-12-19; see the "Done" table)**. valid (Linux 0600 already) | P2 | S | `src/dev/dev_tpm.c` (via a `host_*` call), `src/host/host_win.c`, README | - |
| D25 | VGA renderer reads registers/framebuffer without the lock (formal data race) | **done (WP-J):** registers and palette copied under the lock. Was valid; harmless by construction. Seqlock/atomic snapshot | P3 | S | `src/dev/dev_vga.c`, `dev_display.c` | - |
| D26 | INT 15h AH=86h `UNLOCK()` assumes lock depth 1: assert it | **done (WP-J):** `plat_lock_depth`; no wait unless held once. Was valid | P3 | S | `src/core/machine.c`, `src/plat.h` | - |
| D27 | Exit handlers: unknown exits `die()` | = S10 | - | - | - | - |
| D28 | Attach pipe is the model transport; reuse for control/serial | agree; basis for F2 | - | - | `src/attach_win.h` | - |

### 2.4 Code style

| ID | Finding | Status | Pri | Eff | Files | Depends |
|---|---|---|---|---|---|---|
| C1 | Unity build of headers | **fixed** (4f05c7e, feature/modules: one `.c` + `.h` per module, separate objects). Left (CODING.md backlog 5): per-module state structs, a device table, the Windows-only headers still included into one file | P2 (rest) | M | `src/core/machine.c`, `src/core/vslop_snap*.c` | - |
| C2 | Very long functions (`main` 262 lines etc.) | valid | P3 | M | platform files, `gdbstub.c` | C3 |
| C3 | Option parsing duplicated in `vslop.c` and `vslop_kvm.c` | valid (both `main()`s parse every option; CODING.md 1.4 already asks for a shared module) | P2 | M | new `src/core/options.c`, both platform files | do last (touches both platform files) |
| C4 | Dense lines; clang-format in CI | valid in parts; a repo-wide reformat is rejected (diff noise, merge pain for two agents); one statement per line in new guest-facing code | P3 | - | CODING.md | - |
| C5 | Narrative history comments; AGENTS.md long (914 lines now) | valid (CODING backlog 7). AGENTS.md "Current state" should move to a short state table + docs/BENCH_REPORTS.md | P2 | M | many; AGENTS.md | - |
| C6 | `char loc[16]` with `"DIMM %d"` trips `-Wformat-truncation` on gcc 13 (test_xhci did not build there) | valid (checked `src/dev/dev_smbios.c` 175; gcc 11 here does not warn) | P1 | S | `src/dev/dev_smbios.c` | - |
| C7 | Ad-hoc `static int told` + `fprintf(stderr)` logging | valid (CODING 5.1, backlog 4) | P2 | M | `src/core/base.c` + callers | - |
| C8 | (found here) `src/dev/dev_virtiofs.c` lines 42-48: empty `#ifndef VFS_MAX_*` blocks left by the split | new, cosmetic | P3 | S | `src/dev/dev_virtiofs.c` | - |

### 2.5 Design verdicts

| ID | Verdict | Status / response | Pri |
|---|---|---|---|
| G1 | WHP/KVM, not a custom hypervisor: keep | agree | - |
| G2 | Portable core, thin platform files: half done | agree; = C3 | P2 |
| G3 | C userspace devices in one process: biggest risk | agree; answered by F6 (sandbox) and section 4 (Rust) | P2 |
| G4 | HLE BIOS: keep for DOS/demo, default to OVMF | partly: OVMF is already what modern guests use (`-bios`); the manager's presets pick it. Making OVMF the CLI default needs OVMF shipped with vslop (licence BSD-2-Clause-Patent, fine) | P3 |
| G5 | Device zoo: virtio-only default profile | disputed as a *default*: Windows needs NetKVM/viofs from `-guest-tools` before virtio works (installer, BitLocker recovery), and the owner's VirtualBox disks boot on AHCI/e1000e. A per-VM "minimal" profile in the manager: yes (Stage S.5) | P3 |
| G6 | One recursive device lock | agree "fine for now"; SEC-006 items one at a time | P2 |
| G7 | Control/serial/GDB over loopback TCP: change | = F1/F2 | - |
| G8 | Python manager that uploads and runs builds | agree it is an RCE service by purpose; mitigated by nohost on instances and F1; keep it bench-only, never in release artifacts (already true) | P2 |
| G9 | Tagged-section snapshots: keep | agree | - |
| G10 | Two AI agents, no human reviewer: add an independent gate | owner decision (Q5) | P2 |

### 2.6 Completeness

| ID | Finding | Status | Pri | Eff | Files |
|---|---|---|---|---|---|
| M1 | CI runs a third of the tests | valid, now 34 of 49 missing (= F3) | P1 | M | workflows, Makefile |
| M2 | Fuzz reproducers never run | valid (= F3); a plain-gcc driver can feed `tests/fuzz/repro/*` to each target's `LLVMFuzzerTestOneInput` under ASan, no clang needed, so it can sit in `make test` | P1 | S | new `tests/test_fuzz_repro.sh`, `tests/fuzz/standalone_main.c`, Makefile |
| M3 | ARCHITECTURE.md out of date (APIC/SMP "KVM only", KVM build without a window) | valid (checked line 75 "-smp N, KVM only so far") | P2 | S | `docs/ARCHITECTURE.md` |
| M4 | Messages name `tools/make_guest_tools.sh`; the script is `.py` | valid (checked: `vslop.c` 3079, 3313; `vslop_kvm.c` 1586, 1779; `bios_disk.c` 9; `tests/test_guest_tools.sh` 7) | P1 | S | those files |
| M5 | Untested paths presented as features | partly: AGENTS.md and README mark them ("never run"); several have since run on WHP (Windows virtio-fs, GDB, nested on AMD). Keep the honest labels; docs/status.js should match | P3 | S | README, `docs/status.js` |
| M6 | No release process (CHANGELOG, versions, signing, reproducible builds) | valid | P2 | M | new CHANGELOG.md, workflows | owner Q6 |
| M7 | Open security items SEC-006/009/011/013 | valid; R3-8, R3-9 also open. SEC-006, 009, 011 and R3-8 fixed (2026-12-19) | see S/D rows | - | - |

### 2.7 Test results in the review

| ID | Result | Now |
|---|---|---|
| T1 | guest_mem, control, config, term_filter, virtio_net, snapshot pass | not re-run (another `make test` uses the machine) |
| T2 | virtiofs 2/762 fail on ext4 (order) | passed 762/762 here; order-dependent all the same (D5) |
| T3 | xhci does not build on gcc 13.3 | C6; gcc 11 here cannot show it |
| T4 | vdi skipped without qemu-img | CI installs qemu-utils; fine |

### 2.8 "How it should be done" and best practices

| ID | Recommendation | Response | Pri |
|---|---|---|---|
| B1 | Rules enforced by tooling, not prose | agree: each CODING.md rule that can be a check becomes one (guest_mem grep exists; add hardening flags, repro, pinned-hash checks) | P1 (via F3/F4/S8) |
| B2 | CODEOWNERS + required approval on guest-facing code | owner decision (Q5); a read-only reviewer agent on `src/dev`, `src/net`, `src/host/host_fs_*`, `src/ctl` diffs is cheap | P2 |
| B3 | Diff-size CI check (~400 lines) | P3: CODING.md 9 already states it; a hard gate would block the module split-type changes | P3 |
| B4 | Fuzz targets per parser, run continuously (ClusterFuzzLite) | agree for CI smoke (5 min/target); OSS-Fuzz later | P2 |
| B5 | Sanitizers by default in debug builds, TSan on threaded code | mostly done in the tests (ASan/UBSan, TSan for the NAT thread); add `make debug` | P3 |
| B6 | Least privilege everywhere | = F1, F2, F6, S9, D24 | - |
| B7 | Fail closed but keep the control plane | = S10; done (WP-G, 2026-12-19) | P2 |
| B8 | Docs generated from code (option help, status) | P3: worthwhile only after C3 (one options table) | P3 |
| B9 | Agents never hold signing keys / admin rights | agree, add to AGENTS.md rule 4 | P3 |
| H1-H7 | The review's 7-step order (nohost, CI, build, transport, sandbox, restructure, secure profile) | adopted with changes: restructure is mostly done; transport after CI | - |

### 2.9 Risks table

| ID | Risk | Response |
|---|---|---|
| K1 | Guest-to-host escape via a device bug | F3 (repro + fuzz smoke), F4, F6; Rust for new guest-facing parsers (section 4) |
| K2 | Cross-VM attack through loopback services | F1 |
| K3 | Manager port abused | F1 (only the stable VM reaches it), S2 |
| K4 | Fixed bugs come back | F3, M2 |
| K5 | Guest exhausts host resources | S5, D2, D3 |
| K6 | Known CVE in a bundled library | F5 + S8 (lock file, OSV-Scanner in CI) |
| K7 | Compromised download | S8 |
| K8 | Users trust it for malware analysis | README warning exists; `-i-understand` flag rejected (P3) |
| K9 | VirtualBox disk used by both programs | partly: on Windows `host_open()` opens with `FILE_SHARE_READ` only, so a second writer is refused either way; but vslop then silently falls back to read-only. Linux has no lock. Say so loudly / refuse; `flock` on Linux | P2 |
| K10 | Codebase outgrows understanding | C1 done; C5, C3 |
| K11 | Windows paths untested: self-hosted WHP runner as a required check | owner decision (Q4); **not** on a public repo for pull requests from forks (a self-hosted runner would run strangers' code on the owner's machine) |

## 3. Work packages

Each package owns the files listed; two packages that must touch a shared
file (Makefile, the two platform files) touch different hunks and merge
in the order given. Each package: its own `feature/*` branch, unit tests
first, "Test on the bench:" in the commit when it needs WHP.

**Shared-file rule.** `src/vslop.c` and `src/vslop_kvm.c` are touched by
WP-A (help text for `-net` only), WP-I (two message strings) and WP-G
(exit handling); merge A, then I, then G. `Makefile` is touched by WP-C
(`test` target) and WP-D (CFLAGS/LDFLAGS); merge D first.

### Order 1 (now, in parallel)

**WP-A Network perimeter (P0/P1).** F1, S1 (NAT part), S5, D10; later S6.
- `-net user` becomes nohost; a new `,host` option restores today's
  behaviour (and optionally `,hostport=N[,N]` for one port at a time).
  The stable instance's command line gets `-net user,host` *before* it
  first runs a build with this change (owner Q1).
- `tools/vslop_mgr.py`: keep forcing nohost; refuse `,host` for instances.
- NAT caps: TCP connections and UDP sockets with LRU eviction and a
  new-connection rate; one counter the virtio-fs budget can share later.
- ISNs from `host_random()` (or a keyed hash per connection).
- Owns: `src/net/net_user.c`/`.h`, `src/net/net_nohost.c`/`.h`,
  `tools/vslop_mgr.py` (-net check only), `tests/test_nohost.*`,
  `tests/test_net_thread.c` (caps), README network section, the `-net`
  help lines in both platform files. Effort M.

**WP-B TPM dependency (P0).** F5/S3 and the TPM half of S8.
- libtpms 0.10.x (current), OpenSSL latest 3.0.x, SHA-256 of each
  tarball checked before use; record versions in a lock file.
- Check Ubuntu's libtpms0 changelog for CVE-2025-49133; pin the `.deb`
  version + hash in `fetch_libtpms.sh`.
- Run `tests/test_tpm.sh` (and `TPM_WINE=1`), then the bench's Windows 11
  guest (TPM state compatibility across libtpms versions: the existing
  `-tpm` file must still load; BitLocker is off on the test disk).
- Owns: `tools/build_mingw_tpm.sh`, `tools/fetch_libtpms.sh`. Effort S.

**WP-E1 Device fixes, firmware tables (P1).** D19, D20, C6, D18.
- Move the MP table to its own area sized from the CPU count (e.g. after
  the ACPI area or below the RSDP with `0x1F0` replaced by the computed
  size); test with `-smp 1/2/4/16`: checksum, RSDP and SMBIOS entry
  points intact (unit test reading guest memory after `machine_reset()`).
- I/O APIC ID within 4 bits (use 0 or `g_ncpu & 0xF` consistently in
  MP, MADT and the register).
- `loc[24]` in SMBIOS. Capability header bytes read-only in `dev_pci.c`.
- Owns: `src/dev/dev_ioapic.c`, `src/dev/dev_acpi.c`,
  `src/dev/dev_smbios.c`, `src/dev/dev_pci.c`, new
  `tests/test_fw_tables.*`. Effort S.

**WP-E2 Device fixes, I/O devices (P1).** D5, D6, D13, D16, D17, D12, D8.
- virtio-net MSS floor 64 (as e1000e); xHCI `CC_CONTEXT_STATE` when
  `xhci_devctx()` is 0 in every command; IDE: clear `dma` wherever `sel`
  changes (EXECUTE DIAGNOSTIC, SRST); `disk_rw_do()` bounds `cnt * ssz`
  itself; e1000e `hl >= tucss + 20` for TCP; `test_readdir` order-free;
  `vgpu_render()` copies under the lock, converts outside.
- Each with a test that fails before (CODING.md 7.1); new reproducers
  for xHCI and IDE into `tests/fuzz/repro/`.
- Owns: `src/dev/dev_virtio_net.c`, `dev_xhci.c`, `dev_ata.c`,
  `dev_e1000e.c`, `dev_virtio_gpu.c`, `src/bios/bios_disk.c`, their
  tests, `tests/test_virtiofs.c`. Effort S-M.

**WP-D Build hardening and pinning (P1).** F4, S8 (non-TPM part).
- Makefile: `-fstack-protector-strong -D_FORTIFY_SOURCE=2` (with -O2),
  `-fPIE -pie -Wl,-z,relro,-z,now`; MinGW: `-Wl,--dynamicbase,--nxcompat,
  --high-entropy-va`, `-fstack-protector-strong` (+ `-lssp` if needed);
  build.bat MSVC: `/guard:cf /sdl /GS` + link `/guard:cf /CETCOMPAT
  /DYNAMICBASE /NXCOMPAT`. Measure `make bench` before/after (the vCPU
  loop and NAT are hot; FORTIFY may cost on `memcpy` paths).
- `fetch_sdl2.sh`: pinned version + hash.
- Owns: `Makefile` (flag lines), `build.bat`, `tools/fetch_sdl2.sh`.
  Effort S. Bench: one Windows 11 + one Linux boot with the hardened exe.

### Order 2 (after order 1 merges)

**WP-C CI coverage (P1), needs the owner's OK to edit workflows.** F3,
M1, M2, Actions pinned by SHA (S8), B4.
- `tests/test_fuzz_repro.sh`: a gcc + ASan/UBSan standalone driver that
  runs every file in `tests/fuzz/repro/` through its target; add to
  `make test`.
- CI runs `make test` whole (each script already skips with a reason),
  plus `test_net.sh`/`test_iso_boot.sh`; a pinned runner image; a
  5-minute fuzz smoke per target on a schedule, not per push.
- Owns: `.github/workflows/*`, `Makefile` (`test` target),
  `tests/test_fuzz_repro.sh`, `tests/fuzz/standalone_main.c`. Effort M.

**WP-F Control-plane transports, step 1 (P1).** F2 (first half), S1 rest,
S2 token echo, S9.
- Control port: also listen on a named pipe (Windows, the `attach_win.h`
  DACL pattern: owner/SYSTEM/Administrators, `FILE_FLAG_FIRST_PIPE_INSTANCE`,
  `PIPE_REJECT_REMOTE_CLIENTS`) / AF_UNIX 0600 (Linux): `-control
  pipe:NAME`. vslop-manager.exe switches to it.
- Serial: `-serial pipe:NAME` (WinDbg/kd speak named pipes natively) and
  optional `tcp:PORT,token=T` (first line = token); the manager forces the
  token on its instances and `vslop_serial.py` sends it.
- `vslop_ctl.py gdb-proxy`: refuse non-loopback, warn on Windows hosts;
  document `gdb-stdio` as the default.
- `vslop_mgr.py list`: no tokens (a separate `token NAME` command).
- Control token: not printed when the owner gave it.
- Owns: `src/ctl/control.c`/`.h`, `src/ctl/serial_tcp.c`/`.h`,
  `src/host/host_win.c`, `src/host/host_posix.c` (pipe/unix listeners),
  `tools/vslop_ctl.py`, `tools/vslop_serial.py`, `tools/vslop_mgr.py`
  (after WP-A), `src/manager_win.c`, `src/manager_core.h`. Effort L.

Done (2026-12-19, branch wp-f-transport): `-control pipe:NAME[,token=]`
(Windows named pipe with the attach DACL, first instance, no remote
clients; Linux AF_UNIX 0600 in `$XDG_RUNTIME_DIR` or a path, peer uid
checked), beside a TCP port, one session at a time over both; no token on
a pipe unless given (vslop greets first). `-serial tcp:PORT,token=T` and
`-serial pipe:NAME`. A given token is never printed. vslop-manager starts
every VM with `-control pipe:ID` and resets/shuts down through it;
`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` for its child processes (S11).
`vslop_ctl.py`: `pipe:NAME`/`unix:PATH`, token `none`, gdb-proxy
loopback-only + Windows warning, gdb-stdio first in the docs.
`vslop_mgr.py`: `list` without tokens, `token NAME`, a forced serial token
for builds that know it. `vslop_serial.py`: `--token`, pipe addresses,
`mgr:` fetches the token (old managers: none). Tested on Linux (unit,
sockets, a KVM guest), under Wine (named pipes, manager `--selftest`
with Reset through the pipe); not on WHP / real Windows (needs the new
vslop_mgr.py on the host). Open: an owner-only DACL on `vm.cfg` (S9), the
manager relay (F2 second half).

**WP-I Docs and messages (P1/P2).** M3, M4, D11, D24 (README part), S12
comment, C8, K9 message.
- Owns: `docs/ARCHITECTURE.md`, README, the two message strings in each
  platform file, `src/bios/bios_disk.c` comment line (coordinate with
  WP-E2: merge E2 first), `tests/test_guest_tools.sh` comment. Effort S.

### Order 3 (later)

**WP-G Guest-proof exits (P2).** S10/SEC-009, B7: unknown exits stop the
vCPUs and mark the VM "crashed"; control, attach and snapshot stay up.
Owns `src/vslop.c`, `src/vslop_kvm.c` (exit switch), `src/ctl/control.c`
(after WP-F). Effort M; bench run on WHP needed.
*Done (2026-12-19, branch wp-g-exits):* `src/core/vm_crash.c` (state,
`-on-crash stop|exit`, `VSLOP_DEBUG=crashtest`), `crash()` in both
platform files for every run-time `die()`/`CHECK()`, `ctl_held()` +
stat/resume/snapshot/reset in control.c (small), window titles, exit code
nonzero after a crash. Tests: test_control.c `test_crashed`,
`tests/test_crash_linux.sh` (KVM; real emulation failure from
`tests/crash_mmio.S`), and a WHP bench run through the manager (real
emulator failure + crashtest on CPU 0 and 1, reset, exit codes). B7 done.

**WP-H Sandbox (P2).** F6/S4. Step 1, cheap: Windows job object (no child
processes, `JOB_OBJECT_LIMIT_ACTIVE_PROCESS` 1, kill-on-close) and process
mitigation policies (`SetProcessMitigationPolicy`: no child process,
strict handle checks, image load from system/own folder); Linux
`PR_SET_NO_NEW_PRIVS` + a Landlock rule set covering only the files
given on the command line (+ `-snapdir`, `-share` roots). Step 2: seccomp
allow-list; Windows restricted token / AppContainer (WHP partitions from
an AppContainer need a test first: CODING.md 4.3). Owns new
`src/host/sandbox_win.c`, `src/host/sandbox_posix.c` and a call in each
`main()` after start-up. Effort L. Depends on WP-F (sockets/pipes open
first) and WP-G.
**Steps 1 and the seccomp half of step 2 done (2026-12-19, branch
worktree-agent-afbe2bfe18f5d6428):** `-sandbox on|off` (default on;
`src/core/sandbox.c`, `src/host/sandbox_posix.c`, `src/host/sandbox_win.c`;
SECURITY.md "The process sandbox"). Linux: no_new_privs, Landlock (paths
from the options only; no TCP bind; per-thread entry in `host_thread()`),
seccomp-bpf allow-list with argument checks, `VSLOP_DEBUG=sandbox` log
mode. **Always on since 2026-12-19 (owner: "sandbox should not be an
option at all"):** `-sandbox` removed (refused, also by vslop_mgr.py),
`sandbox =` in an old `-config` ignored with a note, the log mode only in
`make SANDBOX_DEBUG=1` developer builds; reduced only for the Linux SDL
window and `-audio host` (no_new_privs only, stated in `stat`). Windows: job object (one process, UI limits), six mitigation
policies, token privileges removed; run on WHP (Linux guest, Ubuntu live
desktop through OVMF; escape probe refused). Left: AppContainer /
restricted token / low integrity (needs a WHP experiment and a relaunch;
reasons in SECURITY.md), win32k lockdown for `-display none`.

**WP-J Resource budgets and locks (P2).** D2, D3, D14/D15, D23 (SEC-006):
virtio-fs shares one descriptor budget with the NAT; optional per-share
free-space floor; AHCI/TPM work off the device lock (worker thread with a
bounded queue). Owns `src/dev/dev_virtiofs.c`, `dev_ahci.c`, `dev_tpm.c`.
Effort L.
**Done (2026-12-19, branch wp-j-budgets):** D2, D3, D14, D15, D23, and
the small D4 (ASCII), D7, D21, D25, D26; SECURITY.md "Resource budgets
and locks". The AHCI worker has no queue of its own: the port's PxCI/PxSACT
bits are the queue, and the worker takes whole ports. The last of
SEC-006, descriptors per e1000e TX doorbell, done 2026-12-19: 1024
descriptors / 4 MB per register write, the rest from `e1k_poll()`.

**WP-K Structure (P2/P3).** C1 rest (state structs, device table), C3
(shared `options.c` filling one config struct), C5, C7, C2, B8. Touches
both platform files and `machine.c`: run when no other package is open on
them. Effort L.

### WP-I status (branch wp-i-docs, 2026-12-19)

Done in f2cab7b unless noted; the rows above keep their findings as
reviewed.

| ID | Done |
|---|---|
| M3 | `docs/ARCHITECTURE.md`: threads per platform, APIC and `-smp` on both, PCI BARs/MSI and the PCI devices, one renderer, the SDL window, VDI + disk_guard, pointer to the module map; also the stale "single-threaded" header of `src/vslop_kvm.c` |
| M4 | `tools/make_guest_tools.py` in both platforms' help and `-guest-tools` error, `bios_disk.c`, `tests/test_guest_tools.sh` |
| D11 | README `-net user`: the guest's traffic is the host's traffic (its IP, logs, abuse reports) |
| D24 | README: the `-tpm` file is as sensitive as the disk (BitLocker). 2026-12-19: owner-only DACL on Windows (`host_file_private()`, `src/host/win_acl.h`; `host_save_file()` keeps a file's own list), 0600 checked on Linux; the manager grants a service the TPM file on its own |
| S12 | comment in `hfs_rename()` (`src/host/host_fs_posix.c`) |
| C8 | empty `#ifndef VFS_MAX_*` blocks removed from `src/dev/dev_virtiofs.c` |
| K9 | an image in use elsewhere is refused on both hosts (Windows: share violation -> `HOST_OPEN_BUSY`, no silent read-only; Linux: `flock()` shared/exclusive, same rule); read-only for lack of permission gets a WARNING block; README "VirtualBox disks". WHP side compiled only |
| CI | `tests/test_tpm_ppi_linux.py` (4a44364): waited for BusyBox 1.30's `/ # ` prompt; the CI runner's 1.36 prints `~ # `; now waits for the banner and an echoed marker |

### WP-K status (2026-12-19)

| ID | Done |
|---|---|
| C3 | `src/core/options.c` (+ `src/ctl/ctl_options.c` for -control/-serial): one table of the shared options with their help; both platform files call `opts_parse()` with an `OptPlat` (own options as a callback, own help). `--opt` everywhere; help from one place. `tests/test_options.sh` (parser + both programs' help, vslop.exe under Wine) |
| C2 | `main()` (KVM) 312 -> 20 lines, `vslop_main()` (WHP) 225 -> 29, split into named steps; disk opening shared as `machine_open_disks()` |
| C1 rest, device table | `machine_devs[]` (register, reset, poll, exit-save) in `machine.c`; `snap_sects[]` (snapshot sections, file order) in `vslop_snap_dev.c`. Same orders as before. Left: per-module state structs; `snap_dev_check()` and Stage 2's sections hand-written |
| C7 | `vlog()`/`log_once()`/`log_limit()`/`log_debug()` + `VSLOP_LOG` in `src/core/log.c`, `tests/test_log.sh`; four modules converted as examples, the rest file by file |
| C5 | AGENTS.md "Current state" -> a table; the long form moved unchanged to `docs/STATE.md` (AGENTS.md 1149 -> 388 lines) |
| C8 | already done by WP-I |
| B8 | half: the help comes from the option table; the `-config` keys (`cfg_opts[]`) are still a separate list, checked against the table by `tests/test_options.sh` |

## 4. C or Rust

The review's analysis is sound: 7 of the 17 SECURITY.md findings
(including both Criticals) are memory-safety bugs that safe Rust turns
into a panic, and the other half are logic/resource bugs no language
prevents. SECURITY.md "Patterns" reaches the same split. What the review
weighs less:

- **Who is attacking.** Today's guests are the owner's own. The largest
  near-term risk reductions (F1, F5, F3/M2, F4, F6) are all in C, cost
  days, and protect every device at once. Rust protects only the code
  that is rewritten.
- **Build cost on this project's machines.** vslop.exe is built three
  ways: MSVC (`build.bat`, CI), MinGW cross on Linux (`make`), and MinGW
  in the bench's development VM, which has ~6 GB free and a host drive
  that is nearly full. A Rust toolchain with the `x86_64-pc-windows-gnu`
  and `-msvc` targets is 1-2 GB per machine and adds cargo to every
  build path and CI job. Feasible, not free.
- **The seam is only half there.** The module split gives each device a
  `.c`/`.h`, but modules still share plain globals (`pm1_sts`, `com1`,
  `vn`; CODING.md backlog 5) and register in four places. A Rust device
  needs a narrow C ABI: `init/reset/pio/mmio/save/load` plus the
  callbacks it uses (`gpa_*` from `guest_mem.h`, `bus_add_*`, PCI,
  `hv_msi`, the lock). The device table (WP-K) is that ABI; build it
  first.
- **Licence.** rust-vmm crates are Apache-2.0 OR BSD-3-Clause; take them
  under either licence (the project is GPL-3.0-or-later since 2026-12-19,
  which Apache-2.0 is compatible with).
- **Guest memory.** All Rust device code must go through one accessor
  over the C `guest_mem.h` (or vm-memory's volatile slices over the same
  RAM mapping); never a `&[u8]` over guest RAM that another vCPU can
  write (that is UB in Rust).

**Recommendation.** Stay in C for now and finish the C safety work
(sections 3, order 1-3). Then one time-boxed Rust pilot, decided by the
owner:

1. Prerequisite: the device table and per-module state struct (WP-K step
   1), so a device is reached only through its ABI.
2. Pilot: **virtio-gpu's command decoder** (`src/dev/dev_virtio_gpu.c`,
   ~670 lines): guest-controlled resource IDs, rectangles and backing
   lists (classic overflow territory), few dependencies (virtqueue
   pop/push, guest memory, the display), an existing unit test, fuzz
   target and Linux/WHP runs to compare against. A static library
   linked into the C binary; `panic = "abort"` plus `catch_unwind` at
   each exported function so a panic becomes a device error, not an
   abort; `#![forbid(unsafe_code)]` outside one FFI module; the existing
   C test and fuzz target drive it unchanged.
3. Decision gate after the pilot: builds on all three toolchains, binary
   size, bench build time, and how well agents work in it. If yes, the
   order is the review's: virtio-fs's FUSE server, then the NAT's packet
   parsing, then xHCI and AHCI; legacy devices and the platform layers
   stay C.
4. Not: a rewrite, C++, Go or Zig (agree with the review).

Cost estimate: pilot 1-2 weeks including toolchain plumbing in Makefile,
build.bat and CI; each further device about its C size again in effort.

## 5. Rejected or deferred

- **Virtio-only default profile (G5):** deferred to a per-VM manager
  profile. As a default it breaks Windows installs before `-guest-tools`
  and the owner's VirtualBox disks. Written as an opt-in (2026-12-19):
  `-profile secure` and the manager's "Linux, secure profile" preset
  (docs/ROADMAP.md Stage S.5).
- **HLE BIOS demoted / OVMF default on the command line (G4):** P3; the
  manager already picks OVMF for modern presets.
- **Repo-wide clang-format (C4):** rejected; style for new code only.
- **Diff-size CI gate (B3):** rejected as a hard check; the guideline
  stays.
- **`-i-understand` flag for risky options (K8):** rejected; the README
  warning and Stage S are the answer.
- **TPM in its own process like swtpm (review caveat):** deferred until
  the sandbox (WP-H) exists; then the TPM is the first thing to move out
  because libtpms/OpenSSL stay C.
- **macOS/BSD rename (S12):** not a target platform; comment only.
- **Moving the manager off TCP entirely (F2 for the manager):** deferred:
  the stable guest must reach it and has no pipe into the host. With F1
  only that one opted-in VM can; a virtio-serial/vsock-style channel
  (the guest agent's virtio-serial port is a ready transport) is the
  long-term replacement - see Q2.

## 6. Questions for the owner

1. **nohost default (F1).** Every VM loses access to 10.0.2.2 (the
   host's own services: the manager, file shares on the host, local web
   servers) unless started with `-net user,host`. The DEV (stable)
   instance must get `,host` in its command line before it runs a build
   with this change. Do any of your other VMs (the Windows 11 guest,
   Ubuntu) use services on the host? Should vslop-manager.exe offer a
   "can reach this computer" checkbox (off by default)?
2. **Manager transport.** Long term, should the bench reach the manager
   through a dedicated guest channel (virtio-serial, as the guest agent
   uses) instead of TCP through the NAT, so even the stable VM needs no
   host network access?
3. **Rust.** Approve the C-first plan and a time-boxed virtio-gpu pilot
   after the device table, or stay C-only? (Toolchain space on the bench
   VM and on D: is the practical constraint.)
4. **CI on the bench.** A self-hosted Windows runner with WHP would test
   the Windows paths automatically, but on a public repository it must
   never run pull requests from forks. Wanted, and under which account?
5. **Independent review.** CODEOWNERS with your approval for `src/dev`,
   `src/net`, `src/ctl`, `src/host/host_fs_*` and `.github/`, or a
   separate read-only reviewer agent per push, or neither?
6. **Releases.** Versions, a CHANGELOG and signed binaries: now, or when
   someone besides you runs vslop?
7. **Workflow edits.** May an agent edit `.github/workflows/` for WP-C
   (CODING.md section 10 reserves that for you)?
8. **LAN reach (S6).** Keep guests able to reach your home network by
   default (printers, NAS), with `restrict=lan` only for test instances?
