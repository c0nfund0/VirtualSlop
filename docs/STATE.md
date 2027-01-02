# Feature state: the details

What runs where, feature by feature, with its history: which tests cover
it, what the owner and the test bench ran on WHP, and what has never run
there. docs/STATUS.md is the short table that points here; this
file holds the long form (moved out of AGENTS.md on 2026-12-19, WP-K / C5,
unchanged). Newer bench results are in docs/BENCH_REPORTS.md, releases in
CHANGELOG.md. When a feature's state changes, update its row in docs/STATUS.md
and its entry here.

**HCS engine (`-engine hcs`, `-gpu partition`, `-hcs-cert`; 2026-12-29,
docs/HCS_ENGINE.md).** vslop.exe hands a Windows guest to Hyper-V's Host
Compute Service. Tested on Linux: `tests/test_hcs.sh` (the create, GPU and
shutdown documents as exact text and parsed by Python's JSON reader,
escaping of quotes, controls, DEL and invalid UTF-8, every option's
policy, the disk plan and header check, a VHD written from a pattern image
and compared with the raw image by qemu-img, the control commands, the
Linux build's refusals), `tests/test_options.sh` (vslop.exe's help under
Wine names `-engine`, `-gpu`, `-hcs-cert`); under Wine vslop.exe refuses
`-share`, `-gpu partition` without `-engine hcs`, and a host without
computecore.dll with the reason. Moved from research/gpup-hcs, whose probe
and viewer ran on the owner's Windows 11 host (NVIDIA): window at 45-48
fps with keyboard and mouse once the certificate was there (run 8), GPU-P
in the guest. **Never run on Windows in vslop.exe**: the elevation check,
the VHD conversion and its access entry, create/start/GPU modify, the
window in-process, shutdown and poweroff, `-hcs-cert create/remove`.

**VHD disks on the native engine (fixed, dynamic; 2026-12-30, 0.7.0,
src/disk/disk_vhd.h).** A `.vhd` is read and written in place, so a VM on
a VHD runs on both engines from one file. Tested on Linux:
`tests/test_vhd.sh` (malformed headers refused, 20000 randomly damaged
images opened or refused without harm under ASan/UBSan, a new block's
writes in the crash-safe order, the file stopped at each step of the
first allocations with the block's write torn, qemu-img's fixed and
dynamic VHDs and vhd_write_dynamic()'s read and written and read back by
qemu-img, vslop refusing a VHDX and a damaged VHD), `tests/test_vhd_linux.sh`
(Alpine on KVM: a dynamic VHD on virtio-blk and a fixed one on AHCI, the
exact size, the guest's writes read back by qemu-img), snapshots and
`-resize` refused (`test_disk_snap.sh`), `vslop clone` into a VHD
(`test_vmlib.sh`), fuzz `vhd`. **Never run on Windows**: the lock against
a running HCS VM in both directions, a VHD Hyper-V wrote (its blocks'
bitmaps may have clear bits: handled, tested only with built images), the
manager's and the window's pickers.

**VHDX disks on the native engine (fixed, dynamic, 512-byte logical
sectors; 2026-12-30, 0.7.0, src/disk/disk_vhdx.h, docs/DISK_FORMATS.md).**
A `.vhdx` is read and written in place, its log replayed after a crash.
Tested on Linux: `tests/test_vhdx.sh` (unit test under ASan/UBSan: 36
hostile files refused, 12 hand-made logs replayed or ignored as they
should be, a crash at every step of four writes with every subset of
unflushed writes and torn writes - each result opens and each sector reads
as before or after; qemu-img 6.2 both ways: its dynamic, fixed, 1 MB and
256 MB-block files read and written by vslop, vslop's files checked,
compared and converted by qemu-img, a never-closed file opened by
qemu-img, a stopped write's log refused read-only and replayed; a VHDX
floppy booting bootdemo on KVM), `tests/test_vhdx_linux.sh` (Alpine on
KVM: `vslop -create`'s VHDX on virtio-blk with a guest write into a new
block, qemu-img's fixed VHDX on AHCI, both checked and compared by
qemu-img after), `vslop clone` into a `.vhdx` and snapshot/`-resize`
refusals by hand, fuzz `vhdx` (its seeds and 3000 random mutations clean).
**Never run on Windows**: a VHDX Hyper-V wrote, the same file under HCS
after the native engine and back, the window's Attach disk with `.vhdx`.

Run on Linux/KVM:
- `tests/bootdemo.img` passes (`make test`).
- FreeDOS 1.3 boot floppy boots to a working `A:\>` (`ver`, `dir`, `mem`).
  Not re-run since the interrupt and serial changes for Linux boot.
- **Linux boots**: `-kernel` starts Alpine's 6.6 "virt" kernel directly, to a
  BusyBox shell on the serial console, with timer and serial interrupts
  through the PIC; `tests/test_linux_boot.sh` repeats it. The kernel's
  CPU-clock calibration against the PIT is rejected on some runs here
  (timing noise; this machine is itself a VM); it then uses a coarser clock.
- **`-timeout` watchdog (2026-12-19).** A test run (`-vga virtio -kernel`,
  test_virtio_gpu_linux.sh's blank test, machine loaded by other guests)
  ran 27 minutes past `-timeout 90`: the guest reached its prompt, no key
  was typed, CPU 0 sat in KVM_RUN. Not reproduced in about 50 runs of
  the same command under CPU load; the code shows no path that loops
  without reaching host_poll()'s check, so the cause is still open (the
  likeliest reading: CPU 0's one-shot wake timer lost, KVM_RUN never
  interrupted while the guest idles). Now a watchdog thread
  (`timeout_watchdog()` in vslop_kvm.c) reports where the loop is 5 s
  past the timeout and wakes CPU 0 once (if that ends the run, it was a
  lost wake-up), and ends vslop with exit code 3 at 10 s past it;
  `VSLOP_DEBUG=loop` prints its line every second.
  `tests/test_timeout_watchdog.sh` (`VSLOP_DEBUG=hangtest` sticks the
  loop on purpose). The same test's other flake, keys typed during a
  boot pause (`sh: syntax error`, then the timeout; 4 of 65 runs under
  load), is fixed with `-waitfor '/ # '`. Windows: vslop.c has no
  `-timeout`, nothing to change.
- **Snapshots (Stage V), 2026-12-18: save and load on a live guest.**
  Control port `snapshot save NAME` / `snapshot load NAME` (paused
  machine; NAME a bare file name in `-snapdir DIR` or the working folder;
  save never replaces a file; `snap_exists()` now uses
  `host_path_exists()`, so a file another process holds open counts).
  Holds RAM, every vCPU (`struct CpuState`: registers, MSRs, XSAVE + XCR0,
  local APIC page, pending events and run state; each CPU reads/sets its
  own on its own thread via `ctl_snap_req[]` in control.h) and every
  device (`src/core/vslop_snap.c` Stage 2 modules, `src/core/vslop_snap_dev.c` the
  rest). `SNAP_VERSION` 4. With a TPM (since 0.6.5, section TPM1) the
  TPM's permanent state is in the snapshot, sealed under -tpm-protect
  user, and a load writes it back to the -tpm file. Load = two passes: check everything (format,
  -m, -smp, devices, disk sizes, KVM vs WHP; a snapshot before 0.6.5: the -tpm file's hash) and change
  nothing if refused, then apply. Refused at save: disk command in
  flight; a `-share` in use by its guest driver. Not held: disk contents
  (not rolled back - load only onto unchanged disks), NAT connections
  (closed on load). Since 0.3 (feature/live-snap-1, 2026-12-19): no RAM
  limit, no RAM copy (host_save_pieces() writes the RAM from guest memory;
  a load reads the rest, checks it, then reads the RAM into guest memory;
  a failed RAM read marks the machine crashed; a file larger than RAM +
  1 GB refused unread), virtio-net, `-nic` and `-drive`
  extras saved (VNT0, DRV0, VBX0; `tests/test_drives_linux.sh` takes a
  live snapshot of Alpine with every extra drive and two cards running
  and loads it twice on KVM). **Never run on WHP: a guest of 4 GB or
  more, virtio-net/-nic/-drive in a snapshot.** A guest of 4 GB or more
  was not run on KVM either (this machine's memory). Run: KVM (`tests/test_snapshot_linux.sh`:
  Linux 1/2/4 CPUs, -noapic, -usb, -tpm, OVMF) and WHP via the manager
  (same driver, Linux: -smp 2 -usb, -smp 4, -smp 1 -noapic, 2026-12-18;
  no MSR/APIC/XSAVE refusals
  logged). **Never run with Windows or a desktop guest** (8 GB guests
  exceed the limit; the bench's D: had 3 GB free).
- **Disk snapshots of a powered-off VM (step 1 of the manager's
  snapshots), 2026-12-19.** `vslop -snapshot VM list|take|restore|delete|repair`
  and the manager's Snapshots window. Overlays are VirtualBox
  differencing VDIs in the VM's `Snapshots` folder; the list is
  `snapshots.cfg` (docs/VM_FORMAT.md); vm.cfg never changes (`-config`
  swaps in the current images). Raw bases get a UUID in snapshots.cfg.
  Newly frozen raw bases (0.5) carry a SHA-256 hash for copies with
  changed file times. Older bases keep their size and time check.
  `tests/test_snapshot_copy.sh` passed on Linux with 328cd72. The 0.4
  harness at 62ab312 read and restored a VDI-only tree made by 328cd72.
  **Portable raw snapshots never run on WHP.**
  Combine (0.7, `vslop -snapshot VM combine -yes`, the manager's
  Combine...: every snapshot deleted, each disk one image with its
  current state) and the progress line of delete and combine (the
  manager's determinate bar): `tests/test_disk_snap.sh` section 10 (chains
  of 1, 2 and 5 snapshots on raw and VDI bases byte-identical, refusals,
  a failed write, every crash point), manager `--selftest` under Wine
  (the question, the bar, the disk kept). detach-disk merge|keep (0.7):
  section 9. The two together: section 11 (a disk set aside combined into
  its file, raw and VDI, every crash point; a detach-disk merge cut off at
  each crash point and finished by combine's repair; one outside the
  folder refused; pending values matched whole), manager `--selftest`
  (Storage's question, then Combine of the VM with the disk set aside).
  **Never run on WHP.**
  Crash-safe ordering (pending /
  drop records, atomic replace of snapshots.cfg, repair). Tests:
  `tests/test_disk_snap.sh` (ASan/UBSan; raw and VDI bases, every state
  against a model, qemu-img check/compare of the merged VDI, 41 simulated
  crash points each repaired, refusals, damaged files), fuzz target
  `snaptree`, `tests/test_disk_snap_linux.sh` (a Linux guest on KVM sees
  its writes kept, undone and merged), the manager selftest under Wine
  running the real vslop.exe -snapshot (pictures `snapshots*.png`).
  **Never run on Windows**: NTFS read-only attribute, MoveFileEx replace,
  exclusive share mode against a running VM, the manager window. Step 2
  (snapshots of a running VM, 0.3): written, see "Live snapshots" below.
- **Live snapshots (0.3 step 2), 2026-12-19: disks and running state
  together.** On a `-config` VM with a writable disk the control port's
  `snapshot save/load NAME` are disk snapshots with a state file
  `Snapshots/{UUID}.state` (`dsnap_live()`, DSN0 section): take and
  restore in the running process through the disk snapshots' crash-safe
  order, the running disks switched without reopening their chains
  (`vdi_push()`, `vdi_switch()`). Tests: `tests/test_disk_snap.sh`
  sections 6-7 (push/switch on raw and VDI, qemu-img; live take/restore
  with refusals and 22 crash points), `tests/test_live_snap_linux.sh`
  (KVM: Alpine writes the disk after a save, the load undoes the disk
  writes and RAM; a cold start and the merge back afterwards).
  **Never run on Windows** (the WHP build compiles): NTFS share modes
  with the VM's own handles, the read-only attribute on images the VM
  has open, Windows and desktop guests.
- **Live snapshots step 3 (0.3), 2026-12-19: the manager and `vslop
  snapshot NAME` on a running VM.** Control port `snapshot take NAME
  [NOTE]` / `restore NAME [KEEP]` (%XX-encoded words; pause, operate, run
  on), `vslop snapshot NAME take|restore` through the VM's control pipe
  (ctl/vmlib.c; delete/repair refused while it runs), the manager's
  Snapshots window runs that for a running VM (Delete off, Restore of a
  powered-off snapshot off, with the reason). Tests: `test_control.sh`
  (the new words' parsing), `test_vmlib.sh` (unit with a fake pipe; KVM:
  take, restore -keep, delete refused on a running bootdemo library VM;
  Wine: vslop.exe snapshot take through the stand-in's control pipe),
  `test_live_snap_linux.sh` (restore with keep while running, the disk
  checked), `test_manager.sh` (--selftest: the buttons and reason while
  running, the take going to `vslop snapshot`; picture
  `snapshots-running.png`). **Never run on Windows.** Online delete is
  a later item (ROADMAP Stage V).
- **vslop set (0.4, 2026-12-20, branch feature/0.4-vmops).** `vslop set
  NAME KEY=VALUE ...` and `--list` (`vl_set()` in `src/ctl/vmlib.c`;
  `mgr_set_key()`, `mgr_set_finish()` in `src/manager_core.h`, sharing the
  Settings dialog's limits `MGR_RAM_MIN/MAX`, `MGR_CPUS_MAX`,
  `mgr_boot_ok()`, `MGR_TOKEN_MIN`; vslop's own check
  `opts_check_words()` in `src/core/options.c`, the write through the
  platform's `host_save_file()`). Tests: `tests/test_vmlib.sh` (unit: a
  round trip with repeated keys, removal, 22 refusals each with its reason
  and vm.cfg unchanged, refused while running and on a broken vm.cfg;
  KVM part: `build/vslop set` with the real option checks, refused while
  running; Wine: `vslop.exe set` with vslop.exe's checks). **Never run on
  Windows.**
- **vslop clone (0.4, 2026-12-20, branch feature/0.4-vmops).** `vslop
  clone NAME NEWNAME`: the plan in `vl_clone()` (`src/ctl/vmlib.c`: what
  is copied, renamed or made absolute, the new vm.cfg with a new SMBIOS
  UUID and new MACs, `mac=` on each `net` line, unless `--keep-mac`;
  `mac=` parsed by `net_parse()` in `src/net/net_user.c`, unit-tested in
  `tests/test_nohost.c`), the files in `dcopy_clone()` (`src/disk/disk_copy.c`: the current
  state of each disk through snapshots.cfg read with `disk_open()`,
  written as a raw file or a new dynamic VDI (`vdi_create_dynamic()`),
  zero blocks skipped; the space check; the temporary folder and its
  rename through `DsnapHost.rename_dir`/`rmdir`). Tests:
  `tests/test_vmlib.sh` (unit: the plan for a VM with every kind of path;
  refusals; KVM: a raw disk and a VDI under a snapshot cloned, `cmp` and
  `qemu-img check`/`compare`, the leftover of an interrupted clone
  removed, the clone boots bootdemo; refused while running; Wine:
  vslop.exe clone, a share path made absolute). Not tested: the space
  refusal (no small drive here), large disks. **Never run on Windows.**
  **Linked clones** (`--linked SNAPSHOT`): `vl_link_job()` in vmlib.c
  (the source snapshot's image per disk through the host hook
  `linked_image` = `dcopy_linked_image()`), `dc_link_build()` in
  disk_copy.c (a differencing VDI per disk on that image, the clone's
  snapshots.cfg with one snapshot marked `linked = 1`, the source's
  record added through `dsnap_link_add()` before the rename);
  `linked-clones.cfg` read by `dsnap_links()` (disk_snap.c, untrusted:
  bounded, bare folder names only, fail closed), checked by
  `ds_links_guard()` in disk_snap_ops.c on delete and restore. Tests:
  `tests/test_disk_snap.sh` section 8 (delete/restore refused for the
  snapshot and its ancestors, stale record ignored, 11 hostile files
  refused, the clone's own base never deleted), `tests/test_vmlib.sh`
  (unit: the plan; KVM: a clone linked to a snapshot of a raw disk +
  VDI, nothing copied, the source refuses delete/restore, the clone
  boots and takes a live snapshot, a stale record ignored), manager
  `--selftest` under Wine (the tick box, vslop.exe clone --linked; Delete...
  of a VM with a live linked clone or a damaged record file refused, a
  stale record not), `tests/test_disk_snap_linux.sh` section 5 (KVM: an
  Alpine guest reads the source snapshot's marker through a linked
  clone on a differencing VDI and writes its own; the source's images
  unchanged by sha256). The parser is `src/disk/linked_clones.h`, shared
  by vslop and vslop-manager.
  **Never run on Windows.**
- **Manager and VM window for the 0.4 operations (2026-12-20, branch
  feature/0.4-vmops).** `src/manager_vmops_win.h`: the VM list's
  right-click menu, Save state (`vslop stop DIR --save` in a worker
  thread), Clone... (`vslop clone`, output read line by line for the
  progress bar; Cancel terminates it and deletes the `.NAME.clone`
  folder's plain files), Settings > Storage > Size... (`vslop -resize`),
  `saved` in the list (`mgr_snap_saved()`), a question before Settings of
  a saved VM. `vslop.exe`: Machine > Save state and power off, the close
  dialog's fourth choice (`CloseOps.can_save/savestate`). Tests:
  `tests/test_manager.sh` (`--selftest` under Wine: saved listed, the
  clone dialog clones through the real vslop.exe, Size... 2 MB -> 1 GB,
  Size... under a snapshot refused, Save state without a control pipe
  refused and the VM shown running again; picture
  `dialog-clone.png`), `tests/test_close.sh` (the fourth choice in both
  dialogs, absent when it cannot run), `tests/test_vmwin.sh` (the menu
  item). Not tested: the right-click menu itself (TrackPopupMenu), a
  Cancel during a real copy, Save state through a real VM's pipe from the
  manager. **Never run on Windows.**
- **Save state (0.4, 2026-12-20, branch feature/0.4-vmops).** Control
  port `savestate` (`ctl_savestate()` in `src/ctl/control.c`: pause, live
  take of "Saved state", power off), `vslop stop NAME --save`, `vslop
  list` state `saved` (`mgr_snap_saved()`), `vslop set` refused while
  saved. Resume: `dsnap_resume_prepare()` (`src/disk/disk_snap_ops.c`,
  called by `opts_parse()`) renames the state file to
  `Snapshots/resume-ID-{UUID}.state` and deletes the snapshot powered
  off; `ctl_resume_set()`/`ctl_start()` keep the CPUs parked from the
  start, a thread loads the file once all are parked (after
  `machine_reset()`), deletes it, resumes. Tests: `tests/test_vmlib.sh`
  (unit: --save on the pipe, refusals, `saved` in list; KVM: bootdemo
  with typed keys saved, listed saved, set refused, resumed with the keys
  on the screen, nothing left; by hand also with -smp 2). Not tested: a
  start cut off between rename and delete, the not-resumable note, a
  Linux or Windows guest. **Never run on Windows.**
- **vslop -resize (0.4, 2026-12-20, branch feature/0.4-vmops).**
  `src/disk/disk_resize.c`: raw images truncated longer; dynamic VDIs get
  more blocks - the map extended in place when it fits, else data slots
  below the new map's end moved (into unused slots, else new ones at the
  end; the old header's block count limits a step, so a nearly full
  image takes two), the new map written there, the header's layout
  switched in one write of its first sector. Refusals: fixed VDI,
  differencing VDI, snapshots (snapshots.cfg, or a child VDI in
  Snapshots/), in use, every block allocated. Tests:
  `tests/test_disk_snap.sh` section 8 (64 MB VDI to 100 MB, 2 GB and 16 TB,
  qemu-img check/compare and size; every write of each crashed: the image
  opens in vslop and reads the same in qemu-img, a second run finishes;
  raw; the refusals). Known: after a crash midway `qemu-img check` may
  count a moved block twice ("allocated blocks mismatch"), as after TRIM.
  **Never run on Windows**, not with a VirtualBox-made VDI.
- **Formats frozen (0.4, 2026-12-20, branch feature/0.4-freeze).**
  "Stable since 0.4" sections in docs/VM_FORMAT.md (vm.cfg, snapshots.cfg,
  linked-clones.cfg, machine state files, TPM and UEFI state; with their
  known quirks), docs/CONTROL_API.md (new: the control port as an API -
  transport, framing, every command with its replies and the release
  that added it; the `version` command, `OK vslop 0.4.0 api 1`, CTL_API in
  src/ctl/control.h) and docs/GUEST_AGENT.md; docs/USAGE.md marks each
  option stable or experimental. linked-clones.cfg got `format = 1`
  (a higher one refused). `tests/test_compat.sh` (in `make test`) loads
  the files vslop 0.2.0 and 0.3.0 wrote (tests/compat/0.2, 0.3: written
  by those releases built from their tags with
  tests/compat/make_fixtures.sh): vm.cfg of each manager preset and one
  with every field (the options -config makes are the old release's; the
  manager's rewrite means the same), the TPM state (tests/test_tpm.c's NV
  index), machine snapshots of bootdemo (one with -smp 2, -usb, a TPM and
  an e1000e) loaded and resumed, disk snapshot trees (the old `-snapshot
  list`; restores read the differencing VDIs the old vslop wrote through
  tests/compat/diskmark.S; 0.3's live snapshot restored into a running
  VM; delete merges), a UEFI store with a variable set under the old
  release (OVMF shell), and every control command of the old help. Run
  on Linux/KVM (25 s). **Never run on WHP**: machine snapshots are
  platform-bound, so WHP has no fixtures; vm.cfg, snapshots.cfg, TPM and
  UEFI files are read by the same code there.
- **vslop commands on the manager's library, and vslop.exe's double-click
  (2026-12-19).** `vslop list [--json]|show|start [--headless] [-- OPTS]|
  stop [--force] [--timeout S]|open|snapshot NAME ...` (`src/ctl/vmlib.c`,
  hosts `src/vmlib_win.h` / `src/vmlib_posix.h`; docs/USAGE.md "vslop
  commands"). Library and vm.cfg/manager.cfg read with manager_core.h's
  parsers; start's command line is `mgr_run_args()` (Linux: without
  `-attach`), running.pid in the manager's format (the manager now also
  re-reads running.pid files when it refreshes its list and when its window
  is activated), the manager's disk check; stop = `shutdown 120` / attach
  power button, `--force` = `poweroff` then the process ends; service VMs
  through their service. Double-click (no arguments, a console of its
  own): starts vslop-manager.exe, or a message box if it is missing.
  Tests: `tests/test_vmlib.sh` (unit: 55 checks incl. start's arguments
  against mgr_run_args(); KVM: start/list/stop/--force on bootdemo; Wine:
  vslop.exe show/start/list/stop/--force with the manager's stand-in child
  in one Wine session, the disk check, usage from a console), the manager
  selftest. **Never run on Windows**: all of the Windows side (the pipe and
  attach-pipe stop, `open`'s viewer, services, the job breakaway, the
  manager picking up a VM started from the command line, the UTF-8
  console output). The double-click branch never ran anywhere (Wine's
  GetConsoleProcessList() returns 0).
- **GDB on WHP with 2+ CPUs, two more crash bugs found and fixed
  (2026-12-17), neither verified on real WHP:**
  1. Bench report 18:51 (re-opened after `whp_clear_halt()`, which fixed
     a real but different problem): `gdb_plat_debug()` recomputed and
     applied the partition-wide exception-exit bitmap from each CPU's own
     thread, independently, right before that CPU's own next entry - the
     bench's instrumented trace caught two CPUs doing this concurrently,
     and WHP left the one that lost the race unable to run
     (`WHV_E_INVALID_VP_STATE`); confirmed by the bench's own experiment
     (set once at setup, never touched again at runtime: 8 sessions, 16
     breakpoint hits, no crash). Fixed: a new platform hook,
     `gdb_plat_intercepts(bp, db)` (declared in `src/ctl/gdbstub.c`), called
     only from `gdb_attach()`, the `Z`/`z` breakpoint handler and
     `gdb_detach()` - all three only once every CPU is already confirmed
     parked - instead of from `gdb_sync()`'s per-CPU, unsynchronized path.
     `#DB` now stays on for the whole gdb session once attached (hardware
     breakpoints, watchpoints and single-step all need it, and recomputing
     it per change bought nothing); `#BP` still turns on and off, but only
     from the `Z`/`z` handler.
  2. Bench report 19:29: with `#BP` always intercepted for the gdb
     session's duration (a consequence of fix 1 above), the *guest's own*
     INT3 (Linux's `text_poke`, Windows) started killing vslop too
     (`whp_exception()`'s re-injection left the next
     `WHvRunVirtualProcessor()` failing with
     `WHvRunVpExitReasonInvalidVpRegisterValue`). The pending-event write
     only set `EventPending`/`EventType`/`Vector`; added
     `InstructionLength = 1` for vector 3 (recalled from the public
     `WinHvPlatformDefs.h` layout, not checked against the real header -
     the part most likely to be wrong if this does not compile) and
     switched to always writing both the pending event and RIP registers
     in one call instead of conditionally.
  **Bench (2026-12-17 21:46):** `vslop.exe` does not compile
  (`InstructionLength` is not in `WHV_X64_PENDING_EXCEPTION_EVENT`), and
  `make test`'s test_nohost/test_net_thread lack the new
  `cpu_state_get/set` stubs. With that one line removed, fix 1 holds on
  WHP: 29 Linux and 13 Windows 11 sessions with 2 CPUs (hbreak and
  software-only), no crash. Fix 2 does not: WHP accepted none of seven
  ways to re-inject a guest's #BP (PendingEvent breaks the next run,
  PendingInterruption is refused), so a guest INT3 during a session with
  a software breakpoint still killed vslop. **Fixed on feature/gdb-int3
  (2026-12-18, run on WHP):** software breakpoints go into free debug
  registers on WHP (`GDB_CAN_SW_DR`), so #BP is not intercepted; past
  four the guest's INT3 is reported to gdb (WHP still takes no #BP back:
  type 6 refused too, ICEBP does not exit on the AMD host). Also: a stop
  on CPU 1 was answered with CPU 0's registers (gdb sends no Hg after a
  stop) - fixed; see docs/BENCH_REPORTS.md 2026-12-18 00:50.
- **Secure Boot (Stage 4b item 7): works on KVM and WHP (2026-12-19).**
  `-bios-vars FILE` turns the firmware's variable store into a CFI flash
  chip on the memory bus (`src/dev/dev_pflash.c`, QEMU pflash_cfi01's command
  set as OVMF's QemuFlash.c probes and uses it; glue in `src/dev/dev_fw.c`);
  FILE holds the store only (QEMU's OVMF_VARS format), saved a second
  after the last write and at exit. One image with a store, or split
  `-bios OVMF_CODE.fd -bios-vars copy-of-OVMF_VARS.fd` (laid out as QEMU's
  two chips). On KVM: shell `setvar` and Linux efivarfs writes survive a
  restart; Ubuntu 22.04's plain (non-SMM) `OVMF_CODE_4M.fd` + a copy of
  `OVMF_VARS_4M.ms.fd` boots shim -> GRUB -> signed kernel with "Secure
  boot enabled" and refuses the unsigned shell (`tests/test_uefi_flash.sh`,
  in `make test`; `tests/test_fw_vars.sh` unit test; fuzz target
  `pflash`). No EDK2 build is needed for that; `tools/build_ovmf.sh`
  builds one from a pinned tag (first run 2026-12-19, edk2-stable202411:
  builds, reproducible hashes, boots shim -> GRUB -> signed kernel with
  Secure Boot on KVM via `OVMF_CODE=... OVMF_VARS=... OVMF_NO_SHELL=1
  tests/test_uefi_flash.sh`; no UEFI shell in it - EDK2 drops it from
  Secure Boot builds). Without
  `-bios-vars` the image is plain memory as before (WHP: Linux via
  OVMF.fd boots on the new build, 2026-12-18). `-bios-vars` is in
  `-config` and `vslop_mgr.py` ("rw"). Old `-bios-vars` files (whole
  images) are refused with a note. Snapshots carry the store (section
  FWV, SNAP_VERSION 5; KVM-run: a load rolls a shell variable back and
  FILE follows). `-bios-vars-from T` (2026-12-18): while FILE does not
  exist, create it from the template T (e.g. OVMF_VARS_4M.ms.fd); for
  vslop_mgr.py, which cannot copy files. **On WHP (2026-12-18):** the
  flash works (OVMF.fd + `-bios-vars`: a shell variable survives a
  restart). **On WHP (2026-12-19, manager, MinGW build with libtpms):**
  split Ubuntu `OVMF_CODE_4M.fd` + `-bios-vars X -bios-vars-from
  images:OVMF_VARS_4M.ms.fd` (the bench's images folder has both files;
  the host manager takes `-bios-vars-from`): Ubuntu 24.04.1 live ISO
  boots shim -> GRUB -> signed 6.8 kernel, `mokutil --sb-state`
  "SecureBoot enabled", lockdown "integrity"; the win11 test disk
  (Windows 11 Home, `-tpm disks:win11.tpm`, BitLocker off, `-net
  user,model=e1000e`) boots with a new `disks:win11-sb.vars`,
  `Confirm-SecureBootUEFI` True, Get-Tpm TpmReady, no TPM errors logged,
  boots again from the same store (Windows added its "Windows Boot
  Manager" entry), and the old `-bios images:OVMF.fd` line still boots
  it (Secure Boot False). Exact lines: docs/USAGE.md "UEFI variables and
  Secure Boot".
  ROMD (2026-12-27): while the chip is in read-array mode the store is
  mapped into the guest read-only (`hv_map_ram()` with `HV_MAP_READONLY`:
  a KVM_MEM_READONLY slot, a WHP range with the read flag only), so
  OVMF's scans of it cost no exits; a command write unmaps it, the next
  array-mode read that exits maps it again (dev_fw.h). On KVM: the bundled
  OVMF (release 0.4.1 build) from 3.3 s / 418,000 exits to 0.8 s / about
  92,000 exits before its first console line; `tests/test_uefi_flash.sh`
  (all four parts), `tests/test_snapshot_linux.sh` with OVMF +
  `-bios-vars`, `tests/test_fw_vars.sh` (map/unmap calls counted).
  **Never run on WHP.**

Run on Windows + WHP (owner-run, 2026-12-17):
- Windows 11 23H2 **installed** and runs (local account via Shift+F10 and
  OOBE\BYPASSNRO); fast.com 1.4-1.7 Gbit/s down (peaks 2.6), 300-430 up.
- The owner's own Ubuntu 22.04 development VM (this machine, a VirtualBox VM
  with 3 snapshot images and a linked clone; disks in VirtualBox.xml) boots
  from `-hda DEV.vbox -vbox-snapshot "Snapshot 2"` to its desktop, mouse and
  keyboard working, files untouched. Fixed on the way: VirtualBox's global
  media registry, a base bigger than its snapshots, and an xHCI event ring
  above 4 GB that stopped all USB interrupts (tests/test_xhci.sh).
- The new text-mode renderer (built-in VGA font) looks right; the control
  port's screenshot works from another guest through 10.0.2.2.
- Paste for a Finnish guest: `-kbd fi` (the default since 2026-12-19; a US
  guest needs `-kbd us`).
- From the stable instance (2026-12-17, agent-run through vslop_mgr.py and
  the control port; nothing pushed to the owner's console):
  - Windows 11 Home ran on ONE CPU with -smp 2 on every earlier run: WHP's
    default CPUID topology made CPU 1 a second package (Home: one package).
    Fixed (`src/core/cpu_topo.h`, shared with KVM): 2 processors, 2 cores.
  - NAT stall: no zero-window probe (RFC 1122 persist); a 1 GB download
    stopped for good with 256 KB waiting and the guest's window 0. Fixed;
    ten 1 GB downloads at 1.3-1.9 Gbit/s afterwards. Likely the cause of the
    "freeze after repeated fast.com runs" (owner confirmed it gone, 2026-12-17).
    `VSLOP_DEBUG=net` now dumps every connection every 5 s.
  - No PMU on WHP: counter MSRs kept writes, so Linux found a fake PMU and
    RDPMC #GP'd in __schedule() -> deadlock (seen with KVM inside the guest).
    Fixed (`src/core/cpu_pmu.h`). A guest on an older vslop.exe (the stable
    instance today) must not run `perf` or turn off the NMI watchdog.
  - First real runs: upload with the sender thread ~1.3-1.5 Gbit/s; control
    port keys/mouse/screen/regs/pause/resume; GDB stub (registers, memory,
    threads; a dropped session leaves the guest running); `-nested` (AMD,
    /dev/kvm in the guest, bootdemo passes under KVM in vslop); virtio-fs
    with Linux's driver (files, dirs, rename, 64 MB md5, links and `..`
    refused); Windows 11's viofs + WinFsp too (bench, 2026-12-17: files,
    folders, Unicode names, 64 MB both ways, read-only share; `.`/`..`
    fixed). Not yet: Linux boot test in the
    nested guest (it hung from the PMU bug; re-run after the fix).
- Plan (owner, 2026-12-17): this development VM moves into vslop as the
  "stable" instance (`-hda D:\VirtualVM\DEV\DEV.vbox`, `-net user,host`
  since builds of 2026-12-18 or later; plain `-net user` before),
  with `tools/vslop_mgr.py` on the host so the agent starts and drives test
  guests (always `-net user,nohost`) itself. Never run DEV in VirtualBox and
  vslop at the same time.
Run on Windows + WHP (owner-run, 2026-12-15/16):
- Ubuntu 24.04.1 desktop live ISO through OVMF (`-bios OVMF.fd -m 4096 -smp 2
  -usb -net user`) to a working desktop: SATA CD, USB mouse and keyboard,
  web pages, ping to internet hosts. The Linux `.vdi` disk of a VirtualBox VM
  boots unchanged. FreeDOS and GRUB on the built-in BIOS take keys with the
  APIC on. Seven Windows-only bugs were fixed on the way (docs/WHP_VERIFY.md
  item 5); `VSLOP_DEBUG=intr` and `VSLOP_DEBUG=xhci` trace interrupts and USB;
  `VSLOP_DEBUG=keys` logs where each key went and USB suspends, for long runs.
  Window keys (until 2026-12-19; now the host key, below): F11 reset, F12 release mouse, Ctrl+Shift+V types the clipboard (`-kbd fi`: Finnish/Swedish guest layout, also for the control port's `keys`); Ctrl+Shift+K switches that layout at run time (also the title-bar menu on Windows and the control port's `kbd us|fi`; title shows it; run on WHP 2026-12-17).
- Windows 11 23H2 installer ISO (`-bios OVMF.fd -m 8192 -smp 2 -usb -net user
  -tpm FILE`, 2026-12-16): setup starts, mouse and keyboard work, and its
  hardware check passes with vslop's TPM, no bypasses (LabConfig was not
  honoured). Installation not finished yet. Fixes on the way: unimplemented
  MSRs exit to vslop (`msr_exit()`; AMD DE_CFG and perf counters), CPUID hides
  the hypervisor, RTC periodic/update interrupts, xHCI EHB when ERDP is
  written before ERSTBA, real key events on the PS/2 path (Shift+F10; Alt+F4
  goes to the guest). `VSLOP_DEBUG=stat` prints where CPU 0 is every 2 s and,
  when the guest goes quiet with interrupts off, dumps code, registers and
  any Windows bug check frames (KeBugCheckEx code and parameters).
  Setup's devices without drivers: the e1000e and the std-VGA. Windows saw a
  0-byte disk because `-create` silently made a 0-byte file (NTFS reserves the
  whole size; not enough free space); `-create` now makes a sparse file and
  checks each step. `VSLOP_DEBUG=ahci` traces SATA commands.
Earlier single sessions:
- `bootdemo.img` and the FreeDOS 1.4 floppy (`144m/x86BOOT.img`, to the
  prompt) boot; F11 and F12 work. Built with the MinGW cross-compiler.
- The benchmark runs; results in `bench/README.md`.
- The BIOS fast path works: BIOS key polls went from 310 thousand to 10.2
  million per second, with bootdemo and FreeDOS behaving normally.
- Not reported on: commands inside FreeDOS, clean window close, the mouse in
  a guest, mode 13h.

Run on Windows by the test bench (2026-12-17): Linux direct boot (`-kernel`,
APIC + 2 CPUs and `-noapic`) to a shell over `-serial tcp:`. Written but never
run on Windows: Linux from
an ISO through the built-in BIOS to a shell (GRUB's menu works; the IDE CD
path after the string I/O fix is untried), `build.bat`. (The CPU count
inside an `-smp 2` guest is checked: Windows 11 sees 2 cores, 2026-12-17.)

Run on Windows by the test bench (2026-12-17): DOS hard disk boot, the PS/2
mouse with CuteMouse (moves and clicks), mode 13h, Alt/Ctrl combinations.
Not demonstrated anywhere: ISO boot through the built-in BIOS on WHP,
string I/O on WHP (`io_string()`).

Device status in one line each (Linux/KVM):
- PIC, PIT, port 61h: the only interrupt path, for every guest.
- i8042: keys arrive as scan codes on IRQ1 (DOS via INT 09h, and Linux);
  INT 09h now tracks Shift/Ctrl/Alt/Caps/Num into BDA 0417h/0418h and
  applies the Alt/Ctrl key-word convention (fixed 2026-12-17); no mouse
  movement through it yet.
- COM1: transmit, receive and interrupts.
- CMOS/RTC: works for Linux; reports UTC by default since 2026-12-19
  (owner's decision; before: host local time, docs/QUESTIONS.md 9);
  Windows guests need `-rtc local` (vslop-manager's Windows 11 preset
  writes it; existing Windows VMs must add it).
- VGA CRT controller: display start and cursor (Linux text console).
- PCI config space with i440FX/PIIX3 and a PIIX3 IDE controller
  (`src/dev/dev_pci.c`); ATA disk + ATAPI CD on it (`src/dev/dev_ata.c`), PIO and
  bus-master DMA (BAR4).
- RAM: any size (`-m`), up to 3 GB below 4 GB and the rest above 4 GB.
- Memory-mapped device bus (`bus_add_mmio()`); on Windows through WinHvEmulation
  (compiles, never run).
- APIC: local APIC in the hypervisor (KVM split irqchip; WHP xAPIC
  emulation), I/O APIC in `src/dev/dev_ioapic.c`, ACPI MADT in `src/dev/dev_acpi.c`,
  MP table. `-noapic` turns it off. F-segment layout (MP, RSDP, SMBIOS,
  BIOS code) in `src/dev/fseg_layout.h` (WP-E1, 2026-12-18): the MP table
  has its own area at F4000h sized for 64 CPUs (before, from -smp 2 the
  RSDP overwrote its end and non-ACPI kernels fell back to one CPU); the
  I/O APIC id is `ioapic_id()` (the CPU count up to 14, else 0 as QEMU),
  the same in the register, MP table and MADT; MSI/MSI-X capability
  headers are read-only to the guest. `tests/test_fw_tables.sh` (-smp
  1..64, checksums, no overlaps, cap headers); `tests/test_linux_boot.sh`
  boots Ubuntu's kernel (build/ubk/vmlinuz) with `acpi=off` at -smp 4/16
  through the MP table on KVM. Runs on KVM; the WHP side is written and
  compiles but has never run (docs/WHP_VERIFY.md item 5).
- Several CPUs: `-smp N`; one thread per extra CPU, one device lock. Runs on
  KVM; WHP side written, never run.
- UEFI: `-bios OVMF.fd` (KVM-tested; Windows written, never run). fw_cfg in
  `src/dev/dev_fwcfg.c`, power management/PM timer in `src/dev/dev_pm.c`; ACPI FACS,
  FADT, DSDT (hand-built AML) and MADT in `src/dev/dev_acpi.c`.
- VirtualBox disks: `.vdi` (dynamic and fixed) read and written in place
  (`src/disk/disk_vdi.c`, `tests/test_vdi.sh` against qemu-img). Snapshots
  (chains of differencing images): `-hda MyVM.vbox` or the newest `.vdi`
  runs the current state, writing only the newest image; `-vbox-snapshot
  NAME` starts from an older one with writes in memory; an image with
  children is never written. `.vbox` reader in `src/disk/disk_vbox.c`;
  `tests/test_vdi_chain.sh` (generated chains, own reference reader), fuzz
  target `vdi` covers chains and `.vbox` files. The owner confirmed a
  cold start of DEV on WHP with the local 0.4 saved-state check fix
  (2026-12-20, docs/BENCH_REPORTS.md).
- Disk safety (2026-12-18, branch feature/disk-safety; after the owner's
  D: filled and a guest's file system was corrupted by the I/O errors):
  `src/disk/disk_guard.c`. A host write failure on the hard disk (full
  drive or any error) no longer reaches the guest: the IDE (PIO, BM-DMA)
  or AHCI (DMA, NCQ) command is held busy (`AtaChan.held`,
  `AhciPort.held`), the machine pauses (`disk_hold` in `ctl_held()`, CPU 0
  parks in `ctl_cpu0_point()`), the console/window title/`stat` say why,
  and the held write is retried every 5 s (or on `resume`) and then
  completed. `-werror report` gives the old behaviour. `-disk-reserve MB`
  (default 2048, 0 off): pause before writing when the image's drive has
  less free (`host_free_space()`, checked every 2 s / 64 MB), auto-resume
  when space returns. INT 13h writes cannot wait (error + console note);
  `-bios-vars`/`-tpm` saves retry every 5 s; snapshot save refuses when
  the drive lacks room. VDI block allocation is crash-safe (block data,
  then nalloc, then map entry; free slots reused). TRIM: IDENTIFY words
  69 (DRAT only), 105, 169 when writable; DSM TRIM over DMA (IDE, AHCI;
  no queued TRIM); raw images get holes (`host_punch()`: fallocate /
  FSCTL_SET_ZERO_DATA), VDI whole blocks are unmapped (ZERO in a
  differencing image). `vslop -compact IMAGE` (raw: holes; VDI: drops zero
  blocks, moves the rest down, truncates). Tested: `tests/test_disk_guard.sh`
  (ASan+UBSan: a failed write at every step of VDI allocation/TRIM, once
  and from there on, image reopened each time; held/retried/resumed
  writes on IDE and AHCI; reserve; TRIM through both controllers; compact
  checked by qemu-img), fuzz targets vdi/ide/ahci, and on KVM
  (`tests/test_disk_safety_linux.sh`): Alpine's blkdiscard on AHCI, IDE
  and a VDI frees 32 MB on the host drive, `-compact` shrinks the VDI;
  under RLIMIT_FSIZE the guest's 16 MB write pauses the VM (`stat`),
  resumes by itself 3 s after the limit is lifted, no guest I/O error,
  MD5 intact. On WHP (2026-12-18, Ubuntu 24.04 live through the manager,
  1 GB raw scratch disk): Linux sees discard (2 GB max), blkdiscard of
  128 MB then reads zeros, mkfs.ext4 + fstrim trims 953 MB with a file's
  MD5 intact after remount; `stat` shows "host drive D:\: N MB free"
  (GetVolumePathNameW + GetDiskFreeSpaceExW work). **Not run on WHP:** a
  really full drive, the reserve pause, `-compact`, the window title, and
  the host-side allocated size after a punch (the manager shows nominal
  sizes only); the host's old vslop_mgr.py refuses `-werror` and
  `-disk-reserve` until reinstalled. The default 2 GB reserve pauses a VM
  whose image's drive has less free than that. `disks:dsafe.img` (1 GB
  sparse scratch) is left on the bench; the manager cannot delete it.
- Display: std VGA in `src/dev/dev_vga.c` (PCI 00:02.0, 1234:1111): DISPI modes
  8-32 bpp, 16 MB framebuffer mapped as RAM through `hv_map_ram()` (KVM slot /
  WHvMapGpaRange). OVMF draws at 1280x800 on KVM; `-screenshot` saves it.
  Windows window display written, never run.
- Screen pictures (`src/dev/dev_display.c`, 2026-12-17): `display_render()`
  draws text (built-in 8x16 VGA font, `src/dev/font_vga16.h`, MIT/X11-licensed
  u_vga16 via `tools/make_font.py`), mode 13h and the framebuffer for every
  display and `-screenshot`/`screen` (now text mode too). Unit-tested
  (`tests/test_display.sh`). The Windows window now draws text and 13h
  through it (`-gditext`: the old GDI/Consolas path): compiles, **untested
  on WHP**. Linux window `-display sdl` (`src/ui_sdl.h`, SDL2 optional,
  `tools/fetch_sdl2.sh` for headers without root): tested only under SDL's
  dummy driver, **never run with a guest on KVM or on a desktop**.
- AHCI (`src/dev/dev_ahci.c`): ICH9 SATA at 00:03.0; `-ahci` (default with
  `-bios`) puts -hda/-cdrom on ports 0/1 instead of IDE; ATA/ATAPI commands are
  dev_ata.h's; NCQ, MSI. Runs on KVM (OVMF, Linux; `tests/test_ahci.sh`).
  WP-J (2026-12-19): a PxCI write runs at most 4 MB of commands itself,
  the rest on a worker thread that lets go of the device lock every 4 MB
  (resets/ST off/snapshot load drop a command it let go for: per-port
  `gen`); per-port buffers. `tests/test_ahci_worker.sh` (threads, TSan),
  `tests/test_disk_safety_linux.sh` part 4 (KVM). Not run on WHP.
- Network (`-net user`): e1000e (82574L) at 00:04.0 in `src/dev/dev_e1000e.c`
  (both transmit queues since 2026-12-17: Windows' driver with RSS on put
  some flows on queue 1, which vslop ignored - a third of DNS queries and
  some connections were lost; fixed in 4dcbd1b);
  user-mode NAT in `src/net/net_user.c` (ARP/DHCP/ICMP to the gateway, UDP + DNS,
  TCP proxy) over `host_sock_*()` platform functions. Runs on KVM with Linux's
  e1000e (`tests/test_net.sh`, needs build/test-alpine.iso; CI). Guests that
  load it crashed more often here than with QEMU's e1000e: nested-KVM noise or
  a device bug, CI will tell. Winsock side compiles, never run.
  Speed (2026-12-16): IPv4 TCP TSO packets go to the NAT whole, one host
  send() and one ACK per transmit batch, window scaling with buffers that
  grow to 256 KB. `tests/bench_net.c` (`make bench`, no hypervisor) drives
  card + NAT like a guest over loopback: upload 95 -> about 2000 MB/s, exits
  and interrupts per MB down 4x. Not yet measured in a real guest.
  Sender thread (2026-12-17): guest -> host TCP data is copied into the
  connection's ring on the vCPU and sent by one NAT thread
  (`nu_sender_main()`), so the guest no longer waits in the host's send()
  (~30 us per 16 KB on WHP); the rules for what it may touch are at the top
  of `net_user.h` and in SECURITY.md ("The NAT's sender thread"). Inline
  sends as before if the thread cannot start. `tests/test_net_thread.sh`
  (in `make test`) runs it under load with ASan/UBSan and TSan. Compiled
  for Windows, never run there.
- virtio-blk (`-hd-bus virtio`, 2026-12-19, branch feature/virtio-blk;
  `src/dev/dev_virtio_blk.c`): the hard disk (`-hda`) on a virtio-blk
  device at 00:07.0 (1AF4:1042) instead of AHCI/IDE; the CD stays on
  AHCI/IDE. `-hd-bus ide|ahci|virtio` (`hd_bus()` in bios_disk.h; default
  unchanged: AHCI with -bios, else IDE; compile-time `-DHD_BUS_DEFAULT=2`
  for a test build), in `-config`, vslop-manager Settings ("Hard disk
  controller") and vslop_mgr.py. Same disk layer as the others (raw, VDI,
  chains); features SEG_MAX, SIZE_MAX, BLK_SIZE, TOPOLOGY (4 KB physical),
  FLUSH (really fdatasync: `disk_flush()`), DISCARD + WRITE_ZEROES (holes
  in raw images, `disk_discard()` for VDI; not offered read-only), RO,
  EVENT_IDX, GET_ID ("VSLOP-VD-0001"); no MQ, no INDIRECT. Disk-full:
  a refused write holds the request (machine paused via disk_guard,
  retried), as AHCI. Per kick at most 32 MB / one queue's worth, the rest
  from `machine_poll()` (`vblk_poll()`). Snapshots: section VBK0, save
  refused while a request is held. Built-in BIOS: INT 13h reads the same
  image, so it boots too. Tested: `tests/test_virtio_blk.sh` (111 checks,
  hostile requests, ASan+UBSan), fuzz target `virtio_blk` (5 min, 3 M
  runs, clean), `tests/test_virtio_blk_linux.sh` on KVM (Alpine: ext4 +
  MD5, fstrim/blkdiscard free host space, VDI + `-compact`, full-drive
  pause/resume, OVMF boot; 128 MB write+fsync 0.57 s vs AHCI 0.46 s -
  AHCI's FLUSH CACHE is a no-op, virtio's syncs). WHP (2026-12-19, test
  build with `-DHD_BUS_DEFAULT=2`, Ubuntu 24.04 live, 2 GB scratch
  `disks:vblk.img`): vda, serial, discard 2 GB, write-zeroes 32 MB, write
  back; mkfs.ext4, 256 MB file MD5 equal after remount, fstrim 1.6 GB,
  discard and write-zeroes read back zeros. Windows: viostor is on the
  guest tools disc (install.ps1 makes it a boot driver; docs/USAGE.md "Moving
  Windows to virtio-blk"), **never run in a Windows guest**.
- virtio-net (**the default since 2026-12-18**: `-net user`; `,model=e1000e` for the Intel card - a Windows guest needs NetKVM from `-guest-tools` first; `src/dev/dev_virtio_net.c`, 2026-12-18,
  branch feature/virtio-net): in the e1000e's place (00:04.0, 1AF4:1041)
  behind the same NAT; CSUM/GUEST_CSUM, HOST_TSO4/6, GUEST_TSO4 (the NAT
  sends up to 64 KB TCP frames to it: `net_card_tso_max()`), MRG_RXBUF,
  EVENT_IDX (added to `dev_virtio.h`: `virtq_set_notify()`,
  `virtq_push_id()`/`virtq_kick_guest()`); kicks off while a transmit batch
  runs, receive kicks always off. Tested: `tests/test_virtio_net.sh` (190
  checks, hostile packets, ASan+UBSan), fuzz target `virtio_net` (5 min,
  3 M runs, clean), `make bench` with `-virtio` (exits per MB: upload 79 ->
  16, download 48 -> 16), KVM: `NET_MODEL=virtio tests/test_net.sh`
  (Alpine's virtio_net: DHCP, ping, DNS, 16 MB down and up, MD5s match).
  WHP (2026-12-18, test build with `-DVNET_DEFAULT=1` through the manager;
  the old host manager refuses `model=`): Ubuntu 24.04 live's virtio_net,
  DHCP, offloads on. Against speed.cloudflare.com, beside the e1000e in the
  same session: 50 MB up in 325-555 ms (e1000e 341-425), 25-99 MB down at
  63-260 MB/s (e1000e 76-222) - the internet path, not the card, is the
  limit at these sizes - but VM exits per MB (VSLOP_DEBUG=net) fell from
  ~440 to ~33 up and ~140 to ~9 down, so the vCPU does far less for the
  same bytes. Windows' NetKVM: on the guest tools disc
  (vslop-tools-netkvm.iso on the share), never run in a guest.
- USB (`-usb`): xHCI at 00:05.0 (`src/dev/dev_xhci.c`, 1B36:000D), HID tablet and
  boot keyboard (`src/dev/usb_hid.c`); keys go to the USB keyboard while the guest
  reads it, else PS/2. OVMF and Linux use it on KVM (`tests/test_usb.sh`).
- Default RAM is 512 MB for every boot path.
- `-noapic` PCI interrupts (2026-12-19): the built-in BIOS (and
  `-kernel`) routes PIRQ A-D to IRQ 10/10/11/11 (ISA bridge 60h-63h),
  sets each function's interrupt line, marks 10/11 level-triggered in the
  PIIX ELCR (4D0h/4D1h, now modelled in `src/dev/pic_pit.c`; snapshot PIC
  section gains the two bytes) and writes a `$PIR` table at F4800h
  (`pci_bios_route()` in `src/dev/dev_pci.c`); only without the APIC.
  `tests/test_fw_tables.sh` checks it, `tests/test_pirq_linux.sh` (KVM):
  Alpine `-noapic` finds INT A -> IRQ 11 and a virtio disk works on
  XT-PIC, and (2026-12-20) the virtio-net card gets a DHCP lease on its
  XT-PIC line. With `-bios` (OVMF) `-noapic` is refused since 2026-12-20:
  vslop gives no ACPI tables without the APIC, OVMF's own have no FADT,
  Linux then clears the ELCR expecting ACPI to route the PCI IRQs, and
  level interrupts are lost (tried on KVM: virtio-net got no DHCP lease).
  Not run on WHP. Known gaps: network: owner measured 1.1 Gbit/s
  down, 310 Mbit/s up on Windows 11/WHP before the speed work above;
  after it (2026-12-17) 1.4-1.7 Gbit/s down (peaks 2.6), 300-430 Mbit/s up.
  Upload is bounded by per-packet cost: one 16 KB TSO packet per transmit
  pass, ~7 MMIO exits of 5-8 us each (half of it Microsoft's instruction
  emulator) plus a ~29 us host send() on the vCPU thread (VSLOP_DEBUG=net).
- **Fixed (owner confirmed, 2026-12-17):** a Windows 11 guest froze on
  WHP after several fast.com runs in a row. Cause: the NAT's missing
  zero-window probe (above). If a network stall comes back:
  `VSLOP_DEBUG=stat,net` and the control port's `stat`/`regs`.
- TPM state encrypted for the Windows user (`-tpm-protect user`, vm.cfg
  `tpm-protect`, vslop-manager Settings > Security; 0.6.5, off by default):
  `src/dev/tpm_file.c` (header `vslopTPM`, version, flags, DPAPI blob;
  entropy = tag + `-uuid` + header), `src/host/tpm_dpapi_win.c`
  (CryptProtectData/CryptUnprotectData, UI forbidden, crypt32 loaded
  from System32 before the sandbox by `tpmf_check()`), conversion both
  ways at the start in `tpm_register()`, a file that does not decrypt
  stops vslop. Tests: `tests/test_tpm_file.sh` (stand-in DPAPI + ASan,
  real DPAPI under Wine: round trip, another VM's UUID, changed and cut
  files, hostile files), `tests/test_tpm.sh` (conversions through the
  device with libtpms; under Wine with DPAPI with `TPM_WINE=1`; the
  Linux vslop on KVM refuses the option and an encrypted file),
  `tests/test_sandbox.sh` (DPAPI after the sandbox under Wine), manager
  `--selftest`. **Never run on WHP / real Windows**: DPAPI under the
  real sandbox, another Windows user, the manager box. Snapshots are not
  encrypted (their RAM holds the guest's secrets anyway).
- TPM 2.0 (`-tpm FILE`; **by default since 2026-12-19 with `-bios` and a
  writable `-hda`: DISK.tpm**, `tpm_default()` called from
  `machine_open_disks()`; `-tpm none` / `tpm = none` for none; not for a
  read-only disk or `-vbox-snapshot` (note), not under `-profile secure`;
  a build without libtpms notes it. vslop-manager's `mgr_tpm_file()`,
  vslop_mgr.py's `default_tpm()`. KVM: `tests/test_defaults_linux.sh`
  (Ubuntu's kernel + OVMF: file made 0600, tpm0; `-tpm none`; read-only
  disk)): CRB at FED40000h (`src/dev/dev_tpm.c`) with libtpms
  behind it (commands on a worker thread off the device lock since WP-J,
  2026-12-19; START reads 1 until done), ACPI `TPM2` + DSDT `MSFT0101`, permanent state in FILE
  (since 2026-12-19, SEC-013: written at most once a second by the
  TPM's worker off the device lock, at once before a snapshot and at exit; unit test
  `tests/test_tpm.sh`, vslop on KVM writes it at exit; **never run on
  WHP**). Only in
  builds linked with libtpms + OpenSSL 3 (then GPLv3, README.md); Linux:
  `tools/fetch_libtpms.sh`, Windows/MinGW: `tools/build_mingw_tpm.sh`,
  both from `tools/third_party.lock` (pinned + SHA-256; 2026-12-18:
  libtpms 0.10.3 on both, OpenSSL 3.5.10 LTS + TRE 0.9.0 for MinGW;
  CVE-2025-49133 and the 2026-12 libtpms advisories fixed; 0.9.x state
  files load, and 0.10.3-written ones load in 0.9.x; on WHP the bench's
  Windows 11 kept its 0.9.6-made `disks:win11.tpm`: `Get-Tpm` TpmReady +
  TpmOwned, lockout counter 0, no TPM errors logged).
  Unit test (`tests/test_tpm.sh`, also under Wine with `TPM_WINE=1`); on
  WHP Windows 11 setup finds and uses it (2026-12-16). Needs the APIC (ACPI)
  to be found. Physical presence (PPI 1.3, 2026-12-17): the QEMU/OVMF
  interface - a 400h-byte area at FED45000h kept across resets, fw_cfg
  `etc/tpm/config`, and an SSDT with the PPI + memory clear `_DSM`
  (`src/dev/tpm_ppi.asl`, compiled into `src/dev/tpm_ppi_aml.h` by
  `tools/make_tpm_ppi.py`; `tests/test_tpm_ppi.sh` runs it in acpiexec).
  Without it Windows logged TPM event 15 (STATUS_OBJECT_NAME_NOT_FOUND, the
  missing `_DSM`) whenever something asked about the TPM, and `Get-Tpm`
  failed (0x80284001); on WHP with it (2026-12-17): no event 15, `Get-Tpm`
  TpmReady, `tpmtool` "PPI Version: 1.3". Linux's `tpm_crb` + `tpm_ppi`
  on KVM (Ubuntu's kernel; Alpine's has no TPM drivers): direct boot and
  OVMF (measured boot: PCRs 0/7 and the event log), and a Clear requested
  from Linux, confirmed at OVMF's prompt with F12, "5 0: Success"
  (`tests/test_tpm_ppi_linux.sh`). Not tried: Windows' tpm.msc "Clear TPM"
  (would reset the test disk's TPM). `VSLOP_DEBUG=tpm` traces every command.
- Security: `SECURITY.md` holds three reviews (2026-12-16; 13 findings plus
  4 from a second pass; a third on 2026-12-18 of the 2026-12-17 additions
  and the host-side tools, R3-1..9). Fixed: SEC-001/002 (host memory writes
  through INT 13h and fw_cfg DMA), 003, 004, 005, 007, 008, 010, 012,
  NEW-1..4, R3-1..6, SEC-009 (WP-G, below) and SEC-006 (the e1000e's
  transmit doorbell last, 2026-12-19: 1024 descriptors / 4 MB per write); the rest open (current
  list in SECURITY.md). All guest
  memory access goes through `src/core/guest_mem.h`. I/O device fixes
  from the external review (WP-E2, 2026-12-18; SECURITY.md "I/O device
  fixes"): virtio-net gso_size floor 64, e1000e TSO TCP header length,
  xHCI commands with no device context, IDE SRST/EXECUTE DIAGNOSTIC drop a
  pending DMA (`ata_select()`), `disk_rw()` 32-bit byte count, virtio GPU
  render converts outside the lock; unit tests only, no guest-visible
  change expected. Fuzz harness in
  `tests/fuzz/` (`make fuzz`, clang from `build/toolchain/`; run single
  inputs under `setarch -R`, clang 14's ASan crashes at start otherwise
  about one run in four here); each reproducer in `tests/fuzz/repro/` must
  run clean. README's "Security" section says vslop is not yet a
  boundary for hostile guests. `docs/security.html` explains SEC-001/002 as a tutorial (cause,
  impact, other languages, rules for C); read it before writing device code.
- Control-plane transports (WP-F, 2026-12-19, branch wp-f-transport):
  `-control pipe:NAME[,token=T]` beside a TCP port (one session at a time:
  a login on the other listener gets `ERR busy`), Windows `\\.\pipe\vslop-NAME` (attach_win.h's
  DACL, first instance, no remote clients; owner = `-attach-owner`),
  Linux AF_UNIX 0600 in `$XDG_RUNTIME_DIR` (or a path; peer uid
  checked); no token on a pipe unless given (vslop greets first);
  `host_local_*()` in control.h's contract. `-serial tcp:PORT,token=T`
  (first line) and `-serial pipe:NAME`. A token the owner gave is never
  printed. vslop-manager gives every VM `-control pipe:ID` (Reset, Shut
  down through it) and passes only stdin/stdout handles to its children
  (`spawn_with()`). `vslop_ctl.py pipe:NAME|unix:PATH`, token `none`;
  gdb-proxy loopback only. `vslop_mgr.py`: `list` shows `token *`, new
  `token NAME`, forced serial token for builds that know it.
  `vslop_serial.py --token`, `mgr:` fetches it. Tested: test_control,
  test_control_net (Linux + `CONTROL_WINE=1` named pipes with
  `tests/test_pipe_client.c`), test_mgr, test_serial_wait, manager
  `--selftest` (Reset through a pipe), a KVM guest. **Not run on WHP /
  real Windows** (pipe DACL enforcement, the manager's pipe use, Python's
  Windows pipe client); the host's vslop_mgr.py must be reinstalled for
  `list`/`token`/serial tokens (the new clients still read the old one).
- Control port (`-control [ADDR:]PORT[,token=SECRET]`, `src/ctl/control.c`):
  a TCP line protocol for another program - an agent in a second vslop
  guest, through 10.0.2.2 - to type, click, take screenshots (PNG), read
  the text screen, CPU 0's registers and guest memory, pause/resume, reset,
  and switch `VSLOP_DEBUG` traces at run time (`debug`). Token required;
  127.0.0.1 by default. Client: `tools/vslop_ctl.py`. Register reads and
  `stat` run on CPU 0's thread (`ctl_cpu0_point()` in each platform's loop);
  pause parks every CPU there and in `ctl_ap_point()`. COM1 over TCP (`-serial
  tcp:[ADDR:]PORT`, `src/ctl/serial_tcp.c`): back-pressure through the UART's
  THRE/TEMT bits (`com1_tx_room`, `com1_tx_resume` in src/dev/uart.c).
  Tested without a hypervisor (2026-12-16): the protocol on the machine
  model (`tests/test_control.sh`, ASan+UBSan), real sockets and threads end
  to end with the Python client (`tests/test_control_net.sh`; Linux, and
  the Winsock code under Wine with `CONTROL_WINE=1`), a fuzz target
  (`tests/fuzz/fuzz_control.c`). **Never run inside vslop on KVM or WHP**:
  the CPU loop hooks, pause, `regs`/`stat` through the hypervisor, and
  `-serial tcp:` with a real guest driver are untested on both.
- GDB stub (`src/ctl/gdbstub.c`, 2026-12-16): the control port's `gdb` command
  stops every CPU and switches the connection to GDB's remote protocol;
  `tools/vslop_ctl.py ... gdb-proxy PORT` (or `gdb-stdio`) for stock gdb.
  One thread per CPU, x86-64 target description with CR0-4/CR8/EFER and
  segment bases, memory through the selected CPU's page tables (walked in
  gdbstub.h over guest_mem.h; `monitor phys`), Z0 (INT3 in guest RAM), Z1,
  Z2, Z4 (debug registers), c/s/vCont (a step moves one CPU), ^C, D/k
  (detach, never kill). Stopping uses the control port's stopping point:
  `ctl_park_step()` saves a CPU's registers on its own thread when it parks
  and writes back gdb's changes when it leaves; `gdb_sync()` applies the
  debug set-up before each guest entry (KVM: `KVM_SET_GUEST_DEBUG`,
  `KVM_EXIT_DEBUG`; WHP: `ExceptionExit` + exception bitmap for #BP/#DB,
  TF, DR0-3/DR7, `WHvRegisterPendingEvent` to hand the guest's own
  exceptions back). Nothing is intercepted unless a debugger has asked; on
  WHP `ExceptionExit` is only switched on with `-control`. Tested without a
  hypervisor (2026-12-16): `tests/test_gdb.sh` (unit tests on the stub
  platform with ASan+UBSan; then stock gdb 12 in batch mode through the
  proxy against `tests/test_gdb_net.c`, a simulated two-CPU machine:
  registers, memory through 4-level tables, break, continue, stepi, hbreak,
  register write, monitor, threads, detach; `GDB_WINE=1` repeats it with the
  Windows build of the socket side under Wine), and `tests/fuzz/fuzz_gdb.c`.
  **On WHP (test bench, 2026-12-17):** 1 CPU - connects, reads registers
  and memory, hbreak/continue/watchpoints all work (Linux, DOS); DOS real
  mode: a breakpoint is hit but the stub reports RIP without CS's base, so
  gdb does not recognise its own breakpoint there (expected - QEMU does
  the same for real mode; a `monitor` note would help). 2 CPUs: software
  breakpoints, several continues and stepi all work; **hbreak (or a
  software break) then continue crashed vslop outright**
  (`WHvRunVirtualProcessor` failing with `WHV_E_INVALID_VP_STATE`) -
  always on the CPU that had *not* hit anything, which was sitting halted
  (idle HLT) when the other CPU stopped. Cause: `gdb_sync()` re-applies
  debug registers to every CPU before its next entry whenever any
  breakpoint/watchpoint changes anywhere (`gdbstub.h`'s "one bitmap for
  the partition, the same from every CPU"), including a CPU currently
  suspended in HLT by WHP's own bookkeeping
  (`WHvRegisterInternalActivityState.HaltSuspend`, the same flag
  `hv_intr_inject()` already had to clear to wake CPU 0 for a real
  interrupt) - writing registers to it while marked so left it unable to
  run again. Fixed (`whp_clear_halt()` in `vslop.c`, called from
  `gdb_plat_set()` and `gdb_plat_debug()`): clear that flag first, the
  same precedent. Bench re-run (2026-12-17 19:29): still crashed; the
  real cause was the exception bitmap being changed while another CPU
  runs, fixed in cccd5c0 and verified on WHP at 21:46 (see "two more
  crash bugs" above). The guest's own INT3 during a session and `stepi`
  on a halted CPU never reporting (really: the wrong CPU's registers
  after a stop) are fixed on feature/gdb-int3 (2026-12-18, WHP); real
  mode reports CS base + IP (`monitor realmode off`). Open questions from before the first real run, still open: TF leaking
  into a stepped PUSHF on WHP.
- Nested virtualization (`-nested`, 2026-12-17): WHP's
  `WHvPartitionPropertyCodeNestedVirtualization` before setup (refused
  clearly with the HRESULT; needs the APIC), CPUID VMX/SVM only with the
  option on both hosts (`src/core/cpu_nested.h`; on KVM the host's
  `kvm_intel`/`kvm_amd` needs `nested=1`), a note if a VMX/SVM MSR reaches
  `msr_exit()`. Research and sources in docs/WHP_VERIFY.md item 8 (AMD
  needs Windows 11 / Server 2022+; the owner's Ryzen 7800X3D on Windows 11
  qualifies). Unit test `tests/test_nested.sh`; in-guest check
  `tools/nested_check.sh`. **Never run on WHP or KVM** (no `/dev/kvm` here
  when written). Without `-nested`, KVM guests no longer see the host's
  VMX/SVM (before, they did when the host had nested=1).
  **Off by default (owner, 2026-12-19):** it was made the default in
  6a17d97 and turned back off the same day, because a Windows 11 guest
  that sees VMX/SVM turns on VBS / Memory integrity (Hyper-V inside the
  guest: slower, and snapshot save refused). `-nested [on]` (config
  `nested = on`) turns it on; `-nested off` (`nested = off`, a CFG_ONOFF
  key) is accepted, the last word wins; `vm_opts.nested_opt` records what
  was said, `nested_default()` in `src/core/options.c` decides: with
  `-noapic` or `-profile secure` an explicit `-nested` is an error (the
  profile accepts `-nested off`). WHP: a refused partition property or a
  failed `WHvSetupPartition` -> an error, as before 6a17d97 (the
  automatic fallbacks of the default-on days are gone: nested is only on
  when asked for, so an error is clearer than quietly running without).
  KVM: a host with nested=0 -> a note and no VMX/SVM. vslop-manager: the
  box is unticked for new VMs, ticked writes `nested = on`, no line means
  off. Snapshots (0.6.5, 2026-12-27; before, `snapshot save` was refused
  while a CPU had CR4.VMXE or EFER.SVME on): snapshot format 7, written
  only when a CPU carries nested state - each CPU's nested MSRs
  (IA32_FEATURE_CONTROL, VM_CR, VM_HSAVE_PA) and the platform's block:
  KVM's struct kvm_nested_state (header checked by `snap_nest_check()`,
  at most `SNAP_NEST_MAX` bytes, the rest checked by KVM) or WHP's
  WHV_X64_NESTED_STATE (8 KB; vendor and flag bits checked). KVM
  (`src/vslop_kvm.c`): KVM_GET/SET_NESTED_STATE in QEMU's order (nested
  MSRs, the "off" state, sregs, nested state, regs); a load is first tried
  on each CPU's thread with the old state put back (`try_set`, run by
  `ctl_snap_try()` in `src/ctl/control.c` before RAM changes), so a block
  KVM refuses leaves the VM as it was. WHP (`src/vslop.c`):
  WHvGet/SetVirtualProcessorState type 0x1002 (Microsoft Learn; the values
  from a newer MinGW-w64 header, MinGW-w64 8.0 has none), no trial: a
  refusal there is reported after the load began. **Never run on WHP.**
  A CPU with VMX/SVM on and no block (a host without the call) is still
  refused (`snap_virt_refused()`), with the host's reason. Tests:
  `tests/test_snapshot.c` (round trips with KVM and WHP blocks, with and
  without `-hyperv`; hostile blocks and MSRs; format 7 without `-nested`
  or support), fuzz `snapshot` (bit 0x20); on KVM (AMD, 2026-12-27)
  `tests/test_nested_snap_linux.sh` with `tests/nested_svm.S`, a tiny
  SVM hypervisor: SVM idle saved and loaded into a fresh vslop, then its
  nested guest runs; the nested guest running (guest mode) saved and
  loaded afresh, it returns to its hypervisor; a VMCB KVM refuses (ASID
  0) and a damaged size refused with the registers unchanged; and
  `tests/test_defaults_linux.sh` (`tests/nested_on.S`: format 7 with SVM
  on, format 5 without `-nested`). Intel's VMX path is the same code with
  KVM's VMX format: **never run on Intel/KVM**. The same script: Alpine sees no `svm` in
  /proc/cpuinfo with no options, and sees it with `-nested` (this host's
  kvm_amd has nested=1).
- Hyper-V enlightenments (`-hyperv [on|off|LIST]`, 0.4, 2026-12-20; off
  by default): research and design in docs/HYPERV_ENLIGHTENMENTS.md (from
  documentation and QEMU's WHPX code, not measured). Policy in
  `src/core/cpu_hyperv.h` (names, needs, what needs the APIC, the WHP
  synthetic processor feature bank, the Hyper-V CPUID leaves for KVM);
  `on` narrows to what the host offers with a note, a list is all or
  refused; `-noapic` with an APIC feature in a list is refused when the
  options are read. WHP (`hyperv_enable()` in src/vslop.c): asks
  `WHvCapabilityCodeSyntheticProcessorFeaturesBanks`, sets
  `WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks` before
  WHvSetupPartition (codes as numbers: this MinGW-w64 predates them), keeps
  the hypervisor bit and the hypervisor's own answers for 40000000h-
  40000010h (relaxed timing set by vslop); `VSLOP_DEBUG=hyperv` logs the
  leaves. **Never run on WHP.** KVM (src/vslop_kvm.c): checks
  `KVM_GET_SUPPORTED_HV_CPUID` and `KVM_CAP_HYPERV_SYNIC2`, writes
  40000000h-40000005h, SynIC on per CPU, `KVM_EXIT_HYPERV` answered
  (hypercalls: invalid code). `tests/test_hyperv_linux.sh` on this KVM
  (Linux 6.8, AMD, 2026-12-20): Alpine 6.6 reports "Hypervisor detected:
  Microsoft Hyper-V" and switches to hyperv_clocksource_tsc_page; a named
  list with -smp 2 and -nested; no Hyper-V without the option; the
  refusals. Every feature
  but `idle` is offered by this KVM. vm.cfg `hyperv` (alone = on),
  vslop-manager Settings > System tick box (keeps a hand-written list;
  `--selftest` under Wine), `vslop_mgr.py` passes it.
  Snapshots with it on (0.6.5, snapshot format 6; docs/HYPERV_ENLIGHTENMENTS.md
  "Snapshots"): KVM saves the synthetic MSRs and the kvmclock, WHP the
  synthetic registers, the per-CPU SynIC pages and timer block and the
  partition's reference time. `tests/test_hyperv_linux.sh` (KVM, AMD,
  2026-12-27): `snapshot check` possible, format 6 with it and 5 without,
  loads refused when the features differ; a Linux guest on the Hyper-V
  clock and stimer0, 2 CPUs, saved and loaded live and in a vslop started
  afresh (clock on from the saved time, synthetic timers firing on both
  CPUs); `tests/test_snapshot.c` (order, format 5/6, hostile values), fuzz
  `snapshot`. **Never run on WHP.**
  `tools/hyperv_bench.ps1` (never run: no PowerShell here) is the
  measurement; QUESTIONS.md 14 what the bench settles.
- **No host access by default (2026-12-18, owner's decision, WP-A of
  docs/REVIEW_PLAN.md; SEC-011 fixed):** `-net user` now behaves as the
  old `-net user,nohost` (`src/net/net_nohost.c`: 10.0.2.2, 127/8 and
  every address the host owns refused, `host_addr_is_local()` cached 2 s;
  TCP reset, UDP and ping dropped; DNS through 10.0.2.3 works).
  `-net user,host` opens the host (`net = user,host`; vslop-manager
  Settings "Guest can reach this computer"); `,nohost` is still accepted;
  both together refused. **The stable instance must run with
  `-net user,host`** once it uses a build with this change.
  `-net user,restrict=internet` (manager: "Block the local network")
  refuses RFC 1918, 169.254/16, 100.64/10, 192.0.0/24, 198.18/15 too, in
  and out (DNS via 10.0.2.3 still works); the LAN stays open by default.
  NAT host-socket limits in `net_user.c` (`nu_tcp_admit()`,
  `nu_tcp_evict()`, `nu_udp_evict()`; fields of `nu`): 1024 TCP (LRU reset
  after 10 s quiet, else refuse), 128 connecting, 100/s in bursts of 400
  (SYN left unanswered), 512 UDP (LRU close); `nu_sockets_open()` for a
  later shared descriptor budget. ISNs from `host_random()` (declared in
  `core/base.h` too). `vslop_mgr.py` keeps forcing `,nohost`, refuses
  `,host`, passes `restrict=internet`. Tested: `tests/test_nohost.sh`
  (296 checks), `tests/test_net.sh` on KVM with both cards (`,host` run +
  a default run where 10.0.2.2 is refused), test_mgr, test_manager +
  `--selftest` under Wine, fuzz `net` 60 s. `make bench`: per-MB costs
  unchanged. **Not run on WHP.** The control port has `poweroff` (vslop exits as on the
  guest's ACPI S5); unit-tested only.
- **Host only, isolated, packet capture (0.4, 2026-12-20):**
  `-net user,restrict=hostonly` (implies `,host`; with `,nohost`
  refused): 10.0.2.2 and DNS only, every other address refused
  (`nu_net_blocks()` in `src/net/net_nohost.c`; UDP replies only from
  127/8 or the resolver). `restrict=isolated`: nothing reaches a host
  socket; DNS to 10.0.2.3 is answered by `src/net/net_dns.c` (one
  question, NXDOMAIN unless the hook `net_dns_entry` knows the name; the
  hook is for 0.4's DNS control, none set yet), DHCP and ping to
  .2/.3 still answered. `-profile secure` only raises restrict 0 to
  internet, so hostonly under the profile is DNS only. Packet capture
  `src/net/net_pcap.c`: `capture=FILE[,capture-max=MB]` per card,
  `ncap_frame()` at `net_backend_tx()` (guest -> NAT) and
  `net_card_receive()` (NAT -> guest, when the card took it), a 4 MB queue
  per card under the device lock, one writer thread per capture
  (`host_pwrite()` with no lock), drop + count when full, the cap ends the
  capture with one log line, a write error too, atexit drains the queue.
  The file: `host_capture_create()` in host_posix.c (O_EXCL|O_NOFOLLOW
  0600; an existing one only if regular, one link, ours) and host_win.c
  (CREATE_NEW + this-user ACL; reuse with FILE_FLAG_OPEN_REPARSE_POINT,
  no reparse point/folder/device, one link). Control `capture start
  [CARD] [NAME]` (bare name in the capture folder, never overwrites) /
  `capture stop [CARD]`; `stat` lines. vm.cfg: capture= confined to (SEC-014) and resolved against
  the VM folder (as `audio = wav:`). vslop-manager: the card dialog's
  Network drop-down (4 modes; host only ticks and greys "reach this
  computer"), net lines up to 1200 bytes (`MGR_NET`) so a capture path
  survives, options the dialog does not show are kept. Tested:
  `tests/test_net_capture.sh` (64 checks: options, pcap records, snap
  length, the file's safety against links/FIFO/folder/hard link, NAME
  rules, capture-max, a full queue never waiting, a failed write, the
  exit drain), `tests/test_nohost.sh` (hostonly/isolated refusals and
  the DNS answers, 5181 checks), `tests/test_net_restrict_linux.sh` on KVM
  (Alpine: hostonly reaches a host HTTP server and not the outside, the
  capture read back by `tests/pcap_check.py` with DHCP both ways;
  isolated: DHCP, NXDOMAIN, 10.0.2.2 and the outside unreachable;
  capture start/stop on the control port with the sandbox on),
  test_config (capture= resolved), test_manager + `--selftest` under Wine
  (the dialog's modes), fuzz target `dns` (reproducer run only: no clang
  here). **Not run on WHP**: none of it (the Windows file create, the
  manager dialog on Windows, Wireshark opening a capture). Port forwarding
  was left out of 0.4 (owner, 2026-12-20).
- DNS control (0.4, drafted 2026-12-20): per card `dns-hosts=FILE`,
  `dns=sinkhole:IP`, `redirect=IP:PORT-HOSTPORT`, `dns-log[=FILE]
  [,dns-log-max=MB]` (docs/USAGE.md). `src/net/net_dnshosts.c` parses the
  hosts file (1 MB, 10000 names, 253/63; IPv6 lines too since the
  IPv6 NAT: AAAA answers, a `%zone` address left out;
  an open-addressing hash table, wildcards looked up by suffix from the
  longest, so a lookup is a few hash probes, not a scan).
  `src/net/net_dnsctl.c`: the options, the answer order hosts > sinkhole >
  this computer's resolver (normal) / NXDOMAIN (isolated), queries the
  NAT cannot read answered FORMERR/NOTIMP once it answers for the card,
  `dns reload` (the file read with no lock, the table swapped under the
  device lock; a bad file keeps the old one), redirects (checked by
  `nu_host_addr()` before the restrict filters, replies mapped back in
  `nu_udp_poll()`), `stat`'s `dns card N:` line. `src/net/net_dns.c` now
  parses a query once (`net_dns_parse()`), builds the answer
  (`net_dns_build()`) and reads a resolver's reply for the log
  (`net_dns_reply()`, bounded: 32 records, 128 name steps).
  `src/net/net_dnslog.c`: the log - a line per query once answered
  (forwarded ones wait for the reply, matched by the guest's port and the
  ID, 64 a card, 5 s, then `no-reply`), names escaped to `\xHH`, 100
  lines a second in bursts of 500 (the rest counted in one note), a 256 KB
  queue a card, one writer thread for all cards, `dns-log-max` (default
  64 MB) with one log line; the file made by `host_capture_create()` as
  `capture=`'s; `dns log [CARD] [N]` and `stat`'s `dns-log card N:` lines.
  vm.cfg: `dns-hosts=` and `dns-log=` confined to the VM folder (as
  `capture=`, SEC-014). vslop-manager: the card dialog's DNS box (log,
  hosts file - one from elsewhere copied into the VM folder as
  `dns-hosts.txt` after asking -, sinkhole); import keeps the names only.
  Tested: `tests/test_net_dns.sh` (163 checks: the parser on hostile
  files, precedence, wildcards, block/0.0.0.0, AAAA/TXT, malformed
  queries, reload, redirect bounds and mapping, the log's lines, escaping,
  flood, cap, links, the default file; TSan: the log writer and a reload
  thread against the vCPU), fuzz targets `dns` (replies too) and new
  `dnshosts` (reproducers only: no clang here), test_config, test_manager
  + `--selftest` under Wine, test_import, and
  `tests/test_net_dns_linux.sh` on KVM (Alpine: hosts entry, wildcard,
  block, sinkhole, TCP and UDP redirects to servers on 127.0.0.1 from an
  isolated card, the log file, `dns log`, `stat`, `dns reload` seen by the
  guest, normal mode logging the resolver's answer). **Not run on WHP**:
  none of it (the Windows file create for the log, the hosts file read
  under the Windows sandbox, the manager's DNS box and its copy, a Windows
  guest's resolver).
- IPv6 in the NAT (0.4, drafted 2026-12-20; on by default, `ipv6=off`):
  `src/net/net_ip6.c` (packet checks with at most 4 extension headers,
  no fragments; NDP for fe80::2, ::2, ::3; Router Advertisements with
  SLAAC prefix fd56:736c:6f70:(2+card)::/64, MTU 1500, RDNSS ::3, a
  router lifetime only when the host has an IPv6 route and the mode lets
  the guest out; echo; ICMPv6 unreachable), IPv6 TCP and UDP in
  `net_user.c` (the same engine, limits and sender thread; MSS 1440, no
  segmentation offload towards the guest over IPv6), `nu_net_blocks6()`
  in `net_nohost.c` (every mode and `,host`; NAT64 under the IPv4 rules;
  6to4/Teredo/mapped refused), `host_tcp_connect6()`/`host_udp_open6()`/
  `host_sock_sendto6()`/`host_sock_recvfrom6()`/`host_addr6_check()` on
  both platforms, AF_INET6 in the Linux sandbox. DNS over ::3 is the
  card's DNS (forwarded to the IPv4 resolver); DNS control answers AAAA
  (hosts file, IPv6 sinkhole, log). Tested: `tests/test_net_ip6.sh` (141
  checks with ASan/UBSan: hostile headers, RA fields per mode and host
  route, NA/DAD, echo, RST/unreachable per refusal and for no route, the
  policy table, ipv6=off), `test_net_dns.sh` (186 + TSan 35: AAAA),
  fuzz `net` (IPv6 seeds; 425 226 libFuzzer runs clean) and `dns`/
  `dnshosts`, `tests/test_net_ip6_linux.sh` on KVM (Alpine: SLAAC,
  ping6 ::2 and fe80::2, AAAA from a hosts entry over ::3, HTTP from
  this host's ::1 through ::2 with `,host`, no default route on an
  IPv6-less host, an outside connection failed in under 10 ms with and
  without the guest's own route, restrict=internet refusing a ULA,
  ipv6=off, the capture's IPv6 frames). **Not run on WHP**: none of it
  (Winsock AF_INET6 sockets and their events, `host_addr6_check()` on
  Windows, a Windows guest's SLAAC and RDNSS, a host with IPv6). Not
  run here: a host with an IPv6 route (this development machine has
  none). vslop-manager has no IPv6 switch (edit the `net =` line).
- Bridged networking (0.6, drafted 2026-12-23): `-net/-nic bridge,ifname=NAME`,
  vm.cfg `net = bridge,ifname=NAME` (docs/BRIDGED_NET.md, with the research
  on Windows: HCN cannot carry frames for a process outside Hyper-V's
  worker; vslop.exe uses a TAP-Windows adapter). `src/net/net_bridge.c`;
  the host's part `host_bridge`: Linux an existing tap (TUNSETIFF
  IFF_TAP|IFF_NO_PI; no device made; a user-owned tap needs no
  capability), Windows `\\.\Global\{GUID}.tap` found by name or GUID,
  media status on, one pending overlapped read, 32 write buffers. Opened
  before the sandbox; afterwards read/write only. MAC from the UUID as on
  internal networks; TSO segmented by the cards. Tested:
  `tests/test_net_bridge.sh` (stand-in SOCK_SEQPACKET adapter through
  host_posix.c's read/write; a real tap in `unshare -rn` with ARP and
  ping, again without CAP_NET_ADMIN), `tests/test_net_bridge_linux.sh`
  (two Alpine guests, virtio-net and e1000e, on a bridge with udhcpd in a
  user namespace, under the sandbox: leases for their UUID MACs, pings to
  the router and each other, `stat`). **Not run on WHP**: all of it.
- Bandwidth limits per card (0.6, drafted 2026-12-23): `rate=`,
  `rate-in=`, `rate-out=` on any card (`src/net/net_rate.c`): a token
  bucket per direction (20 ms burst, at least 16 KB; a frame may leave a
  debt), a queue of a fifth of a second (128 KB-4 MB, 2048 frames) drained
  from net_poll(); the NAT holds off reading sockets while the guest's
  bucket is in debt. Tested: `tests/test_net_rate.sh` (measured through
  the NAT: card 0 4M both ways, card 1 8M in / 2M out, each within 20%
  under and 10% over). **Not run on WHP**.
- Internal networks (0.4, drafted 2026-12-20): `-net internal=NAME`,
  `-nic internal=NAME`, vm.cfg `net = internal=NAME` (docs/USAGE.md
  "Internal networks"; SECURITY.md "Internal networks"). A card on one has
  no NAT: `net_user.c` hands its frames to `src/net/net_inet.c` (TSO
  segmented by the cards, as `net_backend_whole_tso()` says no). Each card
  binds a UDP socket on 127.0.0.1 (before the sandbox) and writes a member
  file (`<id>.member`: port, a random 256-bit key) into the network's
  folder (`$XDG_RUNTIME_DIR/vslop-net/NAME` or `/tmp/vslop-UID/...`, each
  level 0700 and checked; Windows `%LOCALAPPDATA%\vslop\net\NAME` with
  an owner-only ACL, reparse points refused), then reads the others' files
  (a file whose port binds again is stale and removed; more than 15 others:
  refused). Members send hellos once a second sealed under the receiver's
  key (carrying the sender's id and key); frames are sealed under the
  sender's key with a counting sequence (`src/net/net_seal.c`:
  AEAD_CHACHA20_POLY1305, RFC 8439 2.8, the header as AAD and its last 12
  bytes as the nonce; replays and anything not from 127.0.0.1 refused and
  counted). A learning MAC table
  (64 entries, 5 min) sends unicast to one peer, the rest to every live
  one (heard from within 5 s; forgotten after 60 s). Bounds: 16 members,
  frames 14-9018 bytes, 256 datagrams a poll, a full socket drops the
  frame and counts it, a guest with no room leaves datagrams in the socket
  (on the hello tick they are read and dropped, counted). MAC address
  52:54:00 + 3 bytes of ChaCha20's key stream under the VM's UUID (per card), random without
  `-uuid`. `stat` lines per card; `capture=`; snapshot load resets the
  switch's table; the member file removed at exit (atexit; `vslop_exit` on
  Windows). The manager: the card dialog's Network "Internal network" and
  a name field (DNS and host greyed), the list and details pane show it.
  Tested: `tests/test_net_inet.sh` (691 checks, among them RFC 8439's
  vectors and 300 random ones from Python's cryptography with real sockets and
  files: join, hellos, unicast/flood, replay, forged and foreign
  datagrams, a 17th member refused, stale files, folder checks, timeouts;
  ASan+UBSan; and 15 checks of host_win.c's folder and socket code under
  Wine), fuzz target `inet` (reproducers, and 1.1 million libFuzzer runs
  with the toolchain's clang 14), test_manager + `--selftest` under Wine
  (the dialog), and `tests/test_net_inet_linux.sh` on KVM (three Alpine
  guests: virtio-net and e1000e guests on one network ping each other and
  send 2 MB over TCP with the same md5sum; a guest on another network gets
  no answer; `stat`; the capture read back; no member file left). **Not
  run on WHP**: none of it (the Windows folder ACL, Winsock's loopback
  path under the sandbox, the manager dialog on Windows, a Windows guest).
- Instance manager (`tools/vslop_mgr.py` + client `tools/vslop_mgrctl.py`,
  2026-12-17): runs on the Windows host; the agent in the stable development
  guest uploads builds, starts/stops test instances (forced to
  `-net user,nohost`, files only in `--images`/`--disks`/the instance's
  folder, `--protect` for the stable disk) and drives them through their
  control ports at 10.0.2.2. docs/USAGE.md "Running test instances from a guest".
  Tested on Linux only (`tests/test_mgr.sh`: a fake vslop and build/vslop;
  the PE check with build/vslop.exe); **never run on Windows** (process
  flags, junctions, Windows path checks, `poweroff` on WHP).
  Hardened 2026-12-19 (S2/F2; same protocol): `--allow` source allowlist
  (default loopback + listen address), login within 10 s, per-line 600 s,
  `--max-input-kb` 1024, `--max-clients` 4, uploads 2 at once at >= 1 MB/s,
  `--max-builds-mb` 1024, `--min-free-mb` 1024 (a reinstalled manager
  refuses uploads below 1 GB free on its drive - pass a smaller
  `--min-free-mb` if needed). Linux-tested only (`limits_cases()`).
- VM manager and config files (2026-12-17): `-config FILE` (both builds,
  `src/core/vslop_config.c`) turns `key = value` lines into argv entries in
  place of `-config FILE`, so main()'s parser reads them; keys are the
  existing option names only (no `-config`, no `-create`), paths relative
  to the file, 64 KB / 4096 bytes a line / 256 options, UTF-8. vslop.exe
  now carries a manifest (`src/vslop.rc`, `src/vslop.manifest`) setting the
  UTF-8 process code page (Windows 10 1903+) so UTF-8 paths reach
  CreateFileA(); Wine 6 ignores it, so non-ASCII paths are untested.
  `vslop-manager.exe` (`src/manager_win.c`, dialogs in `src/manager.rc`,
  logic in `src/manager_core.h`): a library of VM folders (`vm.cfg`,
  `manager.cfg` for debug flags and extra options, disk, TPM state,
  `console.log`, `running.pid`), New VM with OS presets and `vslop -create`,
  Settings for every option, Start (CreateProcessW, `-config`, output to
  console.log, VSLOP_DEBUG in the environment, one VM per disk), Stop
  (WM_CLOSE to the VM's window, then terminate on confirmation), Reset over
  the control port, Log (tails console.log), Delete, Import from VirtualBox
  (.vbox; refuses DOCTYPE/entities and snapshot disks). Tested: unit tests
  with ASan+UBSan (`tests/test_config.sh`, `tests/test_manager.sh`), and
  `vslop-manager.exe --selftest` under Wine with a stand-in child
  (`tests/test_mgr_child.c`): create, save/load of every setting, quoting
  against CommandLineToArgvW, start, console.log, environment, working
  folder, WM_CLOSE stop, disk-in-use refusal, import, delete; window
  pictures in `build/manager-test/lib/*.bmp`. **Never run on Windows**, and
  the MSVC build (build.bat, CI) has not been compiled yet. Shared folders
  are written as `share = ...` lines, which vslop refuses until `-share`
  exists; there is no second hard disk option (`-hdb`) yet, so the
  manager has none either. (Both settled since: `-share`, and `-drive`
  with the manager's Storage list, 2026-12-19.)
- Import a vslop command line (2026-12-19, `src/manager_import.h`, the
  dialog in `src/manager_win.c`): the Import button is a menu (VirtualBox
  VM, vslop command line). The text is split as cmd.exe would (^ / ` / \
  continuations, ^ escapes, & | < > cut, %VAR%, %~dp0, cd/pushd/start /d,
  set VSLOP_DEBUG) and with the C runtime's quoting; vslop.exe checks
  every option with `vslop -check-args` (`opts_check()` in
  `src/core/options.c`: the option table walked as in a run, die()
  caught with longjmp so every bad option is listed, the end checks of
  opts_parse(); output `ok/bad/unknown/error` lines with a class vm, run
  or extra). The table now names every option (hooks have one entry per
  name) and has a `run` flag (-control, -serial, -record). The manager
  maps the options through vm.cfg's own reader (`mgr_vm_item()`),
  resolves `images:`/`disks:` and relative paths, warns of missing files,
  notes changed defaults (rtc, nested, agent, kbd, TPM), and plans the
  disks in place / moved (rename on the library's drive only, not while
  in use or open) / copied (2 GB spare), TPM state and UEFI vars
  following. Tests: `tests/test_import.sh` (+ `test_import.c`,
  `test_import_chk.c`, ASan/UBSan): the splitter (cases, 20000 random
  texts, 5000 random argv quoted and split back), every option in the
  table and every vm.cfg key round-tripped command line -> vm.cfg ->
  the manager's command line (vslop's -config reader + extra options)
  with the same options, the owner's vslop_mgr.py command, errors,
  conflicts, plans; build/vslop -check-args. `--selftest` under Wine
  drives the dialog with the real vslop.exe (stand-in winhv DLLs): the
  owner's command (folders asked, then given), the vm.cfg and command
  shown, a move into the VM's folder, a bad command's errors; pictures
  `build/manager-shots/dialog-importcmd*.png`. **Never run on Windows**;
  Wine runs vslop.exe in code page 1252, so non-ASCII paths through
  -check-args are untested (the UTF-8 manifest covers Windows 10 1903+).
- Manager look and devices (2026-12-19, `src/manager_ui_win.h` + the
  rewritten dialogs in `src/manager.rc`): a toolbar (ToolbarWindow32, its
  own tips) whose icons, the VM list's guest-type tiles, the state dots and
  the settings categories are drawn at run time at the screen's DPI (GDI
  shapes at 4x, averaged into 32-bit alpha; no image files, nothing
  copied); a details pane; Explorer-themed list views (uxtheme loaded at
  run time, no new link dependency). Settings in nine pages (owner-drawn
  category list; controls shown per page) with lists for the disks (boot
  disk, CD, up to 8 `disk =` lines: add, create through `vslop -create`,
  CD, controller, read-only; never deletes a file), network cards (up to
  4 `net =` lines; one e1000e at most), shared folders (folder picker,
  name, ro, uid/gid), VNC (port, other computers only with a password
  file that exists) and `-bios-vars`. The manager writes format 2 and the
  note line. vm_start() refuses a VM whose boot disk or writable `disk =`
  line a running VM also writes. Import (manager_core.h `mgr_vbox_*`):
  every disk and DVD with its controller, the cards (non-Intel types to
  e1000e, with a note), shared folders, sound; a "not taken over" list
  (port forwards, bridged/host-only/internal/generic/NAT networks, USB
  filters, serial ports, VRDE, NVRAM, more than 4 cards, virtio-SCSI and
  other controllers, extra snapshot chains); an import dialog with the
  summary and "use in place" (default) or "copy" (CopyFileExW, only when
  the disks fit with 2 GB to spare; never for a snapshot chain; VirtualBox
  files only read). Tested: test_manager.c (parsers, format 2 round
  trip, the rich .vbox, service grants for extra disks, shares and the VNC
  password file) and `--selftest` under Wine (130 checks: the disk, card
  and share dialogs filled and their results, VNC refusal without a
  password, every page's controls, format 2 contents after OK, the
  extra-disk refusal, the import dialog, a copy import with the
  VirtualBox disk checked unchanged); pictures of the main window, every
  page and each dialog in `build/manager-shots/` (title bar drawn with
  DrawCaption, as Wine's WM_PRINT leaves it out). **Never run on
  Windows**: the real look (Wine draws its own way: edit borders and
  combo text are missing in its WM_PRINT pictures), DPI changes, the MSVC
  build, an import of a real VirtualBox VM.
- Shared folders (`-share TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N]`, 2026-12-17;
  R3-7 2026-12-19 (owner's choice: root-only unless `,uid=`): Windows hosts
  show one owner - the mounting user (root) or `,uid=`/`,gid=` - with
  folders 0755, files 0644/0444, `,ro` no write bits (`hfs_host_owners` in
  dev_virtiofs.h); WP-J
  2026-12-19: `,reserve=MB` free-space floor -> ENOSPC, one host descriptor
  budget with the NAT in `src/core/fd_budget.c` -> ENFILE, ASCII case
  folding on Windows hosts; vslop_mgr.py passes `,reserve=` since
  2026-12-19, the host's copy once reinstalled): virtio 1.x PCI
  transport in `src/dev/dev_virtio.c` (modern only, split queues, MSI-X + INTx;
  reusable: virtio-serial can sit on it) and virtio-fs (1AF4:105A, one
  device per share at slots 08h-0Fh) with a FUSE server in
  `src/dev/dev_virtiofs.c` over a host file system contract implemented by
  `src/host/host_fs_posix.c` (openat/O_NOFOLLOW walks) and `src/host/host_fs_win.c`
  (NtCreateFile relative to the parent handle, FILE_OPEN_REPARSE_POINT).
  MSI-X helper added to `dev_pci.h` (`pci_add_msix()` etc.). Threat model
  and defences: SECURITY.md "Shared folders". Tested without a hypervisor:
  `tests/test_virtiofs.sh` (in `make test`, ASan+UBSan, about 760 checks
  incl. the escape suite; `VIRTIOFS_WINE=1` runs the Windows build under
  Wine 6, where reparse points cannot be tested), fuzz target
  `tests/fuzz/fuzz_virtiofs.c`. **Never run with a real guest driver** on
  KVM or WHP: `tests/test_virtiofs_linux.sh` (Linux's virtiofs module,
  needs /dev/kvm and build/test-alpine.iso) is written but not run.
  On WHP (bench, 2026-12-17) both Linux's driver and Windows 11's viofs
  + WinFsp work (see "Run on Windows + WHP"); for Windows, READDIRPLUS
  had to give `.` and `..` the directory type (they were listed as files
  and broke recursive deletes; fixed in 2c42065).
  **Live snapshots with a share in use (0.4.3, owner bug #2):** the
  section saves each active share's node table (names, parents, lookup
  counts, generations) and open handles (node, read/write, a listing's
  position); a load reopens files by name (no O_TRUNC/O_CREAT) and walks
  listings back. Refused: a file held open after it was deleted. Format:
  `VFS_SNAP_STATE` on the count; the count-only form (no share in use)
  is unchanged. Tested: `tests/test_virtiofs.c` test_snapshot (853
  checks; Windows build under Wine 816), `tests/test_virtiofs_snap_linux.sh`
  (Alpine on KVM: a file open for reading and one for appending survive
  save, close, load; reads past the dropped page cache). Never run on WHP.
- Guest tools disc (`-guest-tools [FILE]`, 2026-12-17): a second,
  read-only CD drive (AHCI port 2 / IDE secondary slave, its own serial
  number) with virtio-win's viofs and viogpudo drivers, WinFsp and an
  install script (`tools/make_guest_tools.py`). The drive: tested on KVM
  through OVMF (`tests/test_guest_tools.sh`). The disc's install script:
  **never run in a Windows guest**; on WHP it needs the owner to copy
  vslop-tools.iso into the bench's images folder and the new
  `vslop_mgr.py` (it knows `-guest-tools`).
  Ubuntu's boot splash (2027-01-02): `linux/install.sh` runs
  `linux/vslop-logo.sh` (a Plymouth theme "vslop" with
  docs/assets/vslop-icon.png), the same under every engine. Tested:
  `tests/test_guest_logo.sh` (made-up root, stand-ins); **the product path
  never run in a real Ubuntu guest** (the theme itself showed in the HCS
  probe's run hcs-u3, docs/GPUP_PLAN.md 6.7).
- virtio GPU, 2D (`-vga virtio`, `src/dev/dev_virtio_gpu.c`, 2026-12-17,
  merged into bootstrap): the std-VGA at 00:02.0 becomes QEMU's
  virtio-vga (1AF4:1050; BAR0/BAR2 and the VGA ports kept, virtio
  registers and MSI-X in BAR4), so a guest has one display: the VGA until
  a driver runs (DRIVER_OK), then the scanout - black while the driver
  has none (2026-12-19: before, a scanout turned off - Linux's screen
  blank/DPMS off, `echo 4 > fb0/blank` - showed the VGA's stale picture,
  e.g. GRUB's, which looked like a frozen guest; KVM test in
  `tests/test_virtio_gpu_linux.sh`; control port `stat` has a
  `virtio-gpu:` line: status, scanout, commands, errors). Control queue (display info
  1280x800, create/unref, attach/detach backing, set scanout, transfer,
  flush) and cursor queue (the guest's pointer image drawn by vslop on
  top); `display_frame()`/`display_take_dirty()` in `src/dev/dev_display.c`
  report what a flush changed. No EDID, blobs, resize (3D: the next
  entry). Tested: unit
  test with hostile requests (`tests/test_virtio_gpu.sh`, ASan+UBSan),
  fuzz target `virtio_gpu`, OVMF shell on it (KVM), Alpine's virtio_gpu
  (`tests/test_virtio_gpu_linux.sh`, KVM), and on WHP Ubuntu 24.04 live to
  its desktop on virtio_gpu with the pointer working (pointer to screen
  median 12 ms vs 24 with std-VGA). Windows' viogpudo never run. Linux
  makes even its cursor buffer B8G8R8X8 and puts alpha in the X byte:
  the cursor takes the fourth byte as alpha whatever the format.
  **Window resizing (2026-12-18, branch feature/display-resize):** both
  windows are resizable; after the user's resize the picture is scaled
  with bars (`display_view()` in dev_display.h, the tablet maps through
  it) and the guest is asked for the window's size 300 ms later
  (`vgpu_request_size()`: VIRTIO_GPU_EVENT_DISPLAY + config interrupt);
  EDID offered with that one mode (GNOME/Xorg picked 1920x1080 for sizes
  also in Linux's no-EDID list); cursor drawn at the host pointer
  (`vgpu_host_pointer()`); control port `resize W H`. Ran on KVM
  (`tests/test_virtio_gpu_resize_linux.sh`) and on WHP with Ubuntu 24.04
  live through `resize` (7 sizes, each followed in under a second). The
  Windows window's resize, letterbox and pointer code: compiled only.
- **3D GPU (`-gpu3d on`, OpenGL, 0.4.3).** 0.4.0-0.4.2's Venus design
  never started (virgl_renderer_init() refused it). Now virglrenderer
  1.3.0's OpenGL renderer (vrend, Venus off) runs on one GL thread of
  vslop's (`src/host/host_gpu3d.c`), with contexts vslop makes: WGL on a
  hidden window (Windows, libepoxy static), surfaceless EGL (Linux).
  What it took on the owner's Intel UHD 620 (2026-12-22/23, DEV guest
  Ubuntu 22.04): core-profile contexts with a placeholder VAO bound when
  the renderer binds none (the compatibility profile made glDrawPixels
  fail), `virgl_renderer_force_ctx_0()` before each command, every context
  in ws_first's share group, GL errors drained after fill_caps, the
  screen's 2D resources made in the renderer as render targets (Xorg's
  glamor drew on a dumb buffer: "Illegal resource"), the cursor read back
  with read_rect. Result: login screen, GNOME, pointer, glxgears about
  112 FPS, exact-pixel tests, no refused submits. Snapshots: refused with
  a 3D context or resource; a 2D-only guest with 3D on is saved (pixels
  read back) and loaded (made again, uploaded). Diagnostics
  `VSLOP_GPU3D_DEBUG`, `VSLOP_GPU3D_SHADERS`. Manager: Settings >
  Display "3D acceleration". Tests: `tests/test_virtio_gpu.c` (315
  checks, 248 under TSan), fuzz `virtio_gpu`. Firefox's WebRender
  drew no text (2026-12-24, fixed): its packed subpixel glyphs take a
  slot count from "c ? 16 : 4", TGSI UCMP; vrend wrote the constants as
  uintBitsToFloat(uvec4(16U)), denormal floats the UHD 620's Windows
  driver (and Mesa's virgl) flush to zero at compile time, so the shader
  divided by 0. tools/patch_virgl.py patch 1 (both virglrenderer builds)
  selects integer bits; tests/test_gpu3d_snap.c checks picture and GLSL.
  Reproduced with snap Firefox 158 in the DEV guest (Ubuntu 22.04 on the
  owner's vslop) and a small GL program; the fixed build's Windows run is
  the owner's. Asynchronous 3D (2026-12-26, feature/gpu3d-async): the
  renderer thread got a job queue (64 jobs, 16 MB of queued command
  streams); SUBMIT_3D and the RESOURCE_FLUSH read-backs of 3D resources
  (at most 8) are queued and the vCPU goes back to the guest; fenced
  answers are held until the work before them has run, in order
  (`vgpu_held_flush()` from `vgpu_poll()`, woken by `gpu3d_notify`);
  `vgpu_settle()` before a snapshot, reset and load drop the queue. A
  SET_SCANOUT to a 3D resource waits for its first read-back (100 ms
  fallback), which fixed the text ghosting the first async build showed.
  `VSLOP_DEBUG=gpuflush`. Owner's Windows runs: i5-8250U / UHD 620,
  vslbench64 `gpu3d_submit_post` 196 -> 16 µs, all-CPU lost time 7.2% ->
  0.4%, worst stall 6 ms -> 0.3-1.3 ms, glxgears in Ubuntu 150-225 ->
  220-315 FPS, no ghosting; AMD 7800X3D 8 µs before and after. Tests:
  `tests/test_virtio_gpu.c` (402 checks, 248 under TSan). **Open:**
  NVIDIA hosts never tried; a snapshot with 3D on never run on WHP.
- SMBIOS (`src/dev/dev_smbios.c`, 2026-12-17): types 0 (built-in BIOS only;
  OVMF adds its own), 1 (`-uuid U`; default all zeros, as QEMU), 3, 4 (one
  package, -smp cores), 16/17/19 (memory), 32, 127; through fw_cfg for
  OVMF, F-segment entry points (3.0 and 2.1) otherwise. Unit test plus
  dmidecode's own decoder (`tests/test_smbios.sh`); Linux on KVM reads it
  (direct boot and OVMF). On WHP (2026-12-17) Windows 11 reads it:
  Win32_PhysicalMemory "DIMM 0" 4 GB (-m 4096), vendor VirtualSlop,
  product "vslop PC", SMBIOS 3.0, socket "CPU 0" with 2 cores.
- Background VMs (2026-12-18, feature/background-vms): ACPI power button
  (`src/dev/dev_pm.c`; FADT fixed button, PM1 PWRBTN_STS/EN + SCI) and the
  control port's `shutdown [SECONDS]` (forced off after SECONDS):
  `tests/test_power_button.sh` on KVM; on WHP Windows 11 at the lock screen
  shuts down cleanly (6-7 s), Ubuntu 24.04 live reaches its shutdown and
  then waits for "remove the medium", so the timeout switched it off.
  Windows only, **never run on Windows**: `-display none`, `-attach NAME`
  (screen in named shared memory + input pipe, owner/Administrators DACL;
  `src/attach.h` protocol, `src/attach_win.h`), `-service NAME`
  (`src/service_win.h`, `service.log`), and in vslop-manager: Open screen
  (`src/attach_view_win.h`), Shut down, Install/Remove service
  (`src/manager_service_win.h`, elevated `--service-install DIR SID` /
  `--service-remove DIR`, `--dry-run FILE`), Settings for display, UUID
  (Generate) and the guest tools disc. Tested: `tests/test_attach.sh`
  (protocol threads with ASan/UBSan; the Windows producer + viewer under
  Wine, `tests/test_attach_win.c`), manager unit tests and `--selftest`
  under Wine (dialogs, service plan; Wine cannot run services).
  Owner's morning test steps: docs/USAGE.md "Background VMs". The host's
  vslop_mgr.py needs the new copy for `-display`/`-attach`.
- Closing the window (2026-12-18, feature/close-dialog; owner's request):
  the X (WM_SYSCOMMAND SC_CLOSE only) asks - Keep running in the
  background / Shut down the guest (ACPI power button, window stays,
  title says so) / Turn off now / Cancel - through TaskDialogIndirect
  (comctl32 6, now in `src/vslop.manifest`; MessageBox fallback).
  Background hides the window (not destroyed: the manager's WM_CLOSE and
  the message loop keep working) and adds a notification-area icon (click:
  show; menu: show, shut down, turn off); vslop's own console (started
  from Explorer) hides with it; with no icon and no `-attach` the window
  stays. `-close ask|background|shutdown|poweroff` (`close =` in
  -config, manager Settings "Closing the window", vslop_mgr.py). A plain
  WM_CLOSE (manager's Stop, taskkill) still turns off without asking.
  Linux SDL window: no dialog (modal on the vCPU thread); first X = power
  button, second = off; `-close background` refused there. Code:
  `src/ui_close.h` (policy, platform-free), `src/close_win.h` (dialog,
  icon). Tested: `tests/test_close.sh` (unit + `test_close_win.c` under
  Wine: task dialog clicked by its callback, tray icon, fallback, WM_CLOSE),
  SDL two-step in `tests/test_display.c` (dummy driver), manager
  --selftest. **Never run on Windows** (dialog, icon, console hiding).
- Guest agent (`-agent`, 2026-12-18, branch feature/guest-agent): clipboard
  (text) both ways and file transfer; design in docs/GUEST_AGENT.md.
  **The port is on by default since 2026-12-19** (owner): `-agent off`
  (config `agent = off`) or `-noagent`, the last word wins; not under
  `-profile secure` unless `-agent`; `-agent-clip`/`-agent-files` still
  default to both. With the sandbox, the default `vslop-transfer` folder
  is made in the working folder at start (`agent_sandbox_dir()`).
  `tests/test_defaults_linux.sh`: Alpine sees 1af4:1043 with no options.
  virtio-serial (virtio-console MULTIPORT, 00:06.0, 1AF4:1043, port 1
  "org.virtualslop.agent.0") in `src/dev/dev_virtio_serial.c`; protocol in
  `src/ctl/agent_proto.c` (shared with the guest program); host side in
  `src/ctl/agent.c` (files into `-agent-dir` through `hfs_*`); windows:
  clipboard listener + WM_DROPFILES + "Open received files" (vslop.c),
  SDL_CLIPBOARDUPDATE/SDL_DROPFILE (ui_sdl.h); control port `agent`,
  `clipboard [set]`, `drop NAME`; snapshot section VSR0 (refused mid-
  transfer). Guest program `tools/guest-agent/vslop-agent.c` (Windows +
  Linux), on the guest tools disc with virtio-win's vioserial
  (install.ps1 -NoAgent to skip; linux/install.sh). On by default with
  `-guest-tools`. Tested: `tests/test_agent.sh`, fuzz target `agent`,
  `tests/test_agent_linux.sh` on KVM (clipboard and files both ways,
  snapshot refused mid-transfer and the session after a load). WHP
  (2026-12-18): Linux's virtio_console with hand-made messages, and the
  Windows agent in Windows 11 started from SAC: files both ways (3 MB,
  MD5 equal), guest -> host clipboard. Not tried: host -> guest clipboard
  in a desktop session, the windows' clipboard and drops by hand,
  install.ps1 (the host's images folder still has the old disc; the new
  one is on the share as vslop-tools-agent.iso), the host's vslop_mgr.py
  does not know `-agent*` until reinstalled (use `-guest-tools`).
  Protocol 2 (0.4, branch feature/0.4-guest-agent, drafted): INFO_REQ/
  INFO (interfaces: control `agent ip`, manager "Guest IP",
  `vslop show`), POWER (`agent shutdown|reboot`; `shutdown` tries the
  agent, then the button: `agent_clean_shutdown()`, `pm_shutdown_later()`),
  TIME_SET (`agent time-sync`, automatic after a snapshot load, resume,
  poll gap, host clock jump; 10 s rate limit), REPLY; protocol 1 agents
  get "update the guest tools". Tested: `tests/test_agent.sh` 2086 checks
  (hostile lists, unasked answers, ids, timeouts), fuzz seeds,
  `tests/test_agent_linux.sh` on KVM (agent ip, time-sync from 2001,
  clock set after a snapshot load, shutdown through the agent with a
  stand-in systemctl), `test_manager.sh` (mgr_agent_ips), `test_vmlib.sh`
  (show with a hostile answer, stop through the agent). Never run on WHP:
  the Windows agent's new code, the manager's Guest IP row, a service
  stop through the agent, the platform UTC clock on Windows. Desktop
  users lack the clock right on both systems (owner decision open).
- Build hardening and releases (2026-12-18, WP-D, branch wp-d-build):
  Makefile `HARDEN_*` flags (Linux: canaries, FORTIFY 3 or 2, PIE, full
  RELRO, noexecstack, -fcf-protection, stack-clash; MinGW: canaries with
  static libssp, dynamicbase/nxcompat/high-entropy-va, image base above
  4 GB; `HARDEN=0` off), build.bat (MSVC `/sdl /GS /guard:cf`, link
  `/guard:cf /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /CETCOMPAT`; MinGW as
  the Makefile). `tools/check_hardening.py` (ELF via readelf, PE parsed
  in Python incl. CFG/CET/cookie) and `tests/test_hardening.sh` (in
  `make test`). `make bench` and Linux boot times: no measurable change.
  Version: `src/version.h` (0.1.0) + `git describe`; `-version`, help,
  window titles, manager title (`--selftest` checks it). CHANGELOG.md,
  docs/RELEASING.md, docs/REVIEW_POLICY.md, .github/CODEOWNERS.
  `tools/fetch_sdl2.sh` pinned (version + SHA-256). On WHP (manager,
  2026-12-18): the hardened MinGW vslop.exe boots Linux `-kernel -smp 2`
  to a shell (2 CPUs). **Not compiled:** the MSVC flags (`/sdl` turns
  some warnings into errors; CI will tell).
- VM window menus, host key, build identity (2026-12-19, owner: "F11
  reset is a little dangerous", hotkeys under a help menu, "the version is
  always 0.1.0"). Windows: a menu bar (src/vmwin_win.h: Machine, Input,
  Devices, View, Help, and a greyed "Host key: Right Ctrl" at the right);
  Reset and Power off ask (task dialog, Cancel the default; close_win.h's
  own dialog without comctl32 6). The host key, Right Ctrl, in both
  windows (src/ui_vmwin.h, shared with src/ui_sdl.h): every other key goes
  to the guest (F11, F12, Alt, Ctrl+Shift+V); Right Ctrl alone releases
  the mouse; chords R P H Q Del V K F A E T Home. The SDL window has no
  menu: Right Ctrl+R resets on a second press within 5 s (title asks),
  Home lists the keys on the terminal, snapshots and screenshots stay with
  the control port (CPU 0's thread runs that window; the sandbox limits
  where it may write). Title: `NAME - vslop VERSION` + state (ui_title()); no line
  below the picture (owner: the top is enough). The control port's pause
  and snapshot became `ctl_pause_set()` / `ctl_snapshot()` for the window.
  Version: tools/version_info.sh / build.bat write build/gen/vslop_build.h
  (git describe, or `v0.1.0-N-gHASH` counted from the commit that set
  the number - there is no tag yet; build date; VERSIONINFO values);
  `-version` has a third line `built: DATE`; src/versioninfo.rc gives
  vslop.exe and vslop-manager.exe a VERSIONINFO. Tests:
  tests/test_vmwin.sh (ui_vmwin.h natively; vmwin_win.h on a stand-in
  window under Wine: menus, routing, the confirm's buttons, host key, F11/
  F12/Alt to the guest, full screen; pictures in build/vmwin-shots/),
  tests/test_display.sh (SDL dummy driver: F11/F12/Ctrl+Shift+V reach the
  guest's keyboard queue, Right Ctrl+R twice resets, +P, +Del, +V),
  tests/test_version.sh. **Never run on WHP:** the real window's menus,
  dialogs, full screen, snapshot/screenshot/send-files from the menu (the
  file dialog under the sandbox's mitigations), F11 inside a Windows guest,
  the MSVC build's rc with the generated header.
  Another host key (0.4.3, owner bug #4: "Choose another host key"):
  `-host-key rctrl|ralt|rshift|menu|scrolllock|lctrl|lalt` (vm.cfg
  `host-key`; manager Settings > General "Host key"), matched by scan
  code + E0 on Windows and SDL usage on Linux (ui_hostkey_defs[]); every
  message names the chosen key. Tests: test_vmwin.c, test_vmwin_win.c
  under Wine (Menu as host key: Menu+P pauses, Right Ctrl the guest's),
  test_display.c with SDL, the manager's selftest (host-key = ralt
  saved). **Never run on WHP.**
  The menu bar hidden until asked for (2026-12-19, owner: "show only
  when the Ctrl key is pressed"): `-menu auto|always` (default auto;
  vm.cfg `menu`; manager Settings > General checkbox). Auto: no bar at
  start, the title ends in "Right Ctrl: menu" for 8 s (UiTitle.menu_hint);
  Right Ctrl tapped alone releases the mouse, shows the bar and enters
  the menu's loop for the keyboard (WM_SYSCOMMAND SC_KEYMENU, as Alt in
  Explorer); leaving the loop (Esc, a command, a click elsewhere, the tap
  again - seen by a WH_MSGFILTER hook inside the loop) hides it; outside
  the loop Esc and a click into the picture hide it too. vmwin_bar()
  grows/shrinks the window by the bar's height so the client area (the
  picture) keeps its size, moves it up if its bottom would leave the work
  area and back down after; a maximized window cannot grow (the picture
  shrinks a little meanwhile). vslop.c's WM_SIZE ignores these resizes
  (vmw.resizing: not the user's size). Full screen: the tap opens the
  pop-up (as Right Ctrl+Home). Chords never show the bar. Always: the bar
  as before, the tap opens it for the keyboard. Tests: test_vmwin_win.c
  under Wine (hidden at start, title hint, tap shows/hides, client size
  unchanged and window taller, Esc and click hide, Esc's key-up eaten,
  chords do not show it, a command hides it first, moved up at the
  screen's bottom and back, the real menu loop entered by the tap and left
  by Esc and by a second tap, full screen's pop-up, `-menu always`;
  pictures vmwin_window, vmwin_menu_tapped, vmwin_menu_keyboard,
  vmwin_always), test_vmwin.c (title hint, ui_menu_parse), the manager's
  selftest (checkbox saves `menu = always`). **Never run on WHP:** all
  of it - SC_KEYMENU's menu mode and the filter hook on real Windows,
  the resize with DPI scaling and a wrapped menu bar, the WM_SIZE guard
  with virtio-gpu's resize requests.
- Crashed state (2026-12-19, WP-G, branch wp-g-exits; SEC-009): what
  the guest or a failing hypervisor call can cause during the run no
  longer ends vslop. `crash()` in each platform file (unknown exits, KVM
  internal errors/failed entries, WHP emulator failures incl. string I/O,
  exit 5 outside gdb, failed run calls, register/interrupt calls while
  running: `KRUN()` on KVM, `CHECK()` on WHP; `KCHECK()`/`CHECK_SETUP()`
  for vm_create() still die) records the first reason
  (`src/core/vm_crash.c`) and every CPU parks (`ctl_held()` in
  control.c). Control port: `stat` "crashed: REASON", regs/read/text/
  screen/snapshot save work, resume/snapshot load refused, `reset` (or
  the window's Machine > Reset, F11 before 2026-12-19) makes a fresh VM (`machine_reset()` clears it), `poweroff` exits
  nonzero (Windows 1, Linux 2). Window titles say CRASHED. `-on-crash
  stop|exit` (config `on-crash`, vslop_mgr.py): default stop with
  -control/window/-attach/-service, else exit (batch runs keep the old
  behaviour). `debug crashtest` / `VSLOP_DEBUG=crashtest` simulates an
  unhandled exit; `tests/crash_mmio.S` (PCMPESTRI on the I/O APIC page)
  makes KVM's and WHP's emulators fail for real. Tested:
  `tests/test_control.c` test_crashed, `tests/test_crash_linux.sh` (KVM,
  in `make test`). **On WHP (2026-12-19, manager, MinGW build):** the
  real emulator failure (bootdemo + gdb writing crash_mmio into RAM:
  "Could not emulate the access to guest address 0xFEC00000"), and
  crashtest on CPU 0 and CPU 1 (Linux -kernel -smp 2): process stays,
  stat/regs/read/text/screen work, resume refused, reset recovers (Linux
  back to a shell with 2 CPUs; bootdemo reruns), poweroff after a crash
  exit 1, after a recovery exit 0. Not run on WHP: the window title,
  -attach, snapshot save while crashed (D: space), `-on-crash` itself
  (the host's vslop_mgr.py does not know it until reinstalled).
- virtio-rng (2026-12-20, branch feature/0.4-small; docs/ROADMAP_1.0.md
  0.4): `-rng [on|off]`, on by default and kept under `-profile secure`
  (paravirtual, reads nothing from the guest, rate-limited; an untrusted
  guest is better off with good keys). `src/dev/dev_virtio_rng.c`: PCI
  00:18.0, 1AF4:1044, class FF0000h, one queue of 64; bytes only from
  `host_random()` (a failure rolls the request back into the ring: it
  waits, nothing else is given); at most 4 KB per buffer, 64 KB per
  doorbell, a 1 MB/s token bucket 64 KB deep, the rest served from
  `vrng_poll()`. Snapshot section RNG0 (optional: a 0.3 snapshot is
  loaded with `-rng on`, owner 2026-12-20: what 0.2/0.3 wrote keeps
  loading - the PCI function is `snap_optional`, so the snapshot may lack
  it, and the device is left as at power-on; a -rng off snapshot the same;
  refused: the state with `-rng off`, or the state without its PCI
  function). `stat` line. Guest tools
  disc: viorng. Tested: `tests/test_virtio_rng.sh` (ASan+UBSan, 80
  checks), fuzz target `virtio_rng` (seeds; gcc standalone run on 3000
  mutated inputs, clean), `tests/test_snapshot.sh` (RNG0 round trip; a
  0.3-style and a -rng off snapshot load with -rng on), KVM `tests/test_virtio_rng_linux.sh` (Alpine 6.6
  virtio_rng: rng_current virtio_rng.0, 4096 bytes that gzip does not
  shrink, 3 MB in about 3 s; `-rng off`: no device; a snapshot saved
  with `-rng off` loaded into a `-rng on` vslop, the guest goes on). Never run on WHP;
  viorng in a Windows guest never tried.
- virtio-input and the secure profile (2026-12-19, branch
  feature/virtio-input; owner approved, docs/ROADMAP.md Stage S.5):
  `-virtio-input` adds a virtio keyboard (00:10.0) and tablet (00:11.0),
  1AF4:1052 (`src/dev/dev_virtio_input.c`; config select/subsel,
  ABS 0-32767 like the USB tablet, status queue ignored, snapshot
  section VIN0). Host input (both windows, control port, `-attach`,
  `-keys` \U/\p, kbd_push()) goes through `src/core/input.c`: virtio
  while its driver runs (DRIVER_OK + event buffers posted), else USB,
  else PS/2. `-profile secure` (`src/core/profile.c`): needs `-bios`;
  virtio-gpu + virtio-input + virtio-net (restrict=internet, no host);
  no IDE function/ports (`g_ide` in dev_pci.c), e1000e, xHCI; AHCI only
  for -cdrom/-guest-tools; refuses -usb/-ide/-fda/-vga std/-nested/
  -noapic/,host/model=e1000e/rw -share/non-loopback -control and -serial;
  agent only with -agent, file transfer only with -agent-files. `-hda`
  goes on virtio-blk (`g_hd_bus = HD_BUS_VIRTIO`; any other `-hd-bus`
  refused; KVM: the guest sees 1AF4:1042 and no AHCI). Manager preset
  "Linux, secure profile (virtio only)" (`profile = secure` in vm.cfg; a
  new 32 GB disk as the other presets). Guest tools disc: vioinput (+ viohidkmdf) from the pinned
  virtio-win 0.1.302, `install.ps1 -NoInput`. Tested:
  `tests/test_virtio_input.sh` (ASan+UBSan, incl. the profile's checks
  and PCI functions), fuzz target `virtio_input`, KVM
  `tests/test_virtio_input_linux.sh` (Alpine virtio_input + evdev:
  keys, text, arrows, pointer, click, wheel from the control port; then
  `-profile secure` with OVMF + `-kernel`: the same, PCI bus only
  8086:1237/7000/7113 and 1AF4:1050/1041/1052x2). Input delivery on KVM
  waits for the vCPU loop's next poll (kick() is a no-op there), as USB.
- Process sandbox (always on: no option since 2026-12-19, owner's
  decision - `-sandbox` is refused, `sandbox =` in an old `-config` file
  ignored with a note, vslop_mgr.py refuses `-sandbox`; WP-H;
  SECURITY.md "The process sandbox"): `src/core/sandbox.c` (paths
  from the options, status), `src/host/sandbox_posix.c` (no_new_privs,
  Landlock - rule set made before the first thread, `host_thread()` makes
  early threads enter it -, seccomp-bpf allow-list; SIGSYS handler names
  the call, exit 159), `src/host/sandbox_win.c`
  (job object, six mitigation policies, privileges removed). A call
  missing from the allow-list ends vslop: build `make B=build/sandbox-debug
  SANDBOX_DEBUG=1 build/sandbox-debug/vslop` (developer build only;
  `-version` lists `sandbox-debug`), run the failing test with it and
  `VSLOP_DEBUG=sandbox` (logs and lets the call through;
  `VSLOP_SANDBOX_LOG=FILE` collects the lines), and add it. A default
  build has no log mode. `VSLOP_DEBUG=escapetest` / control
  `debug escapetest` tries an escape. `stat` has a "sandbox:" line. SDL
  window and `-audio host`: no_new_privs only (said in that line). Tested: `tests/test_sandbox.sh` (unit, Wine,
  KVM guest + probe) and the whole suite with it on; on WHP through the
  manager: Linux -kernel -smp 2 (reset, poweroff) and Ubuntu 24.04 live
  through OVMF to its desktop in a window, probe refused (errors 367,
  1655). Not run on WHP: -service, -attach, the close dialog/tray icon,
  "Open received files", Windows guests.
- HD Audio (`-audio [host|none|wav:FILE]`, 2026-12-19,
  `src/dev/dev_hda.c`, `src/host/host_audio.c`): ICH6 HDA controller
  (8086:2668, 00:1B.0, 64-bit BAR0 16 KB, MSI at 60h, INTA) with CORB/RIRB,
  the immediate command interface, the position buffer, wall clock, one
  input stream (silence) and one output stream; a codec (1AF4:0021) with
  an audio function group, one stereo DAC (44.1/48 kHz, 8-32 bit, 74 x
  1 dB steps + mute, D0/D3) and a line-out pin. Streams advance by the
  host clock (from `hda_poll()` in `machine_poll()` and on LPIB reads),
  at most 256 KB / 512 descriptor entries per call; hostile lists end in
  a descriptor error. Output goes to a 16384-frame lock-free ring at
  48 kHz stereo s16 (linear resampling), taken by the sink thread: WAV
  file, ALSA (`HAVE_ALSA`, pkg-config at build time; `-audio host`
  switches the Linux sandbox to "lite") or waveOut (Windows; chosen over
  WASAPI: plain C, no COM, the same in MinGW and MSVC, and itself a
  WASAPI shared-mode client; costs some latency). A full ring drops the
  newest frames, an empty one gets silence (counted: `stat`'s `audio:`
  line). Snapshot section HDA0 (registers, streams, codec; the ring is
  not kept). `-profile secure` refuses it (an emulated DMA device, not
  paravirtual). `-config` key `audio` (`off` removes it, `wav:` paths
  relative to the file), vslop_mgr.py (`host|none|wav:FILE`, the file in
  the instance's folders), vslop-manager Settings "Sound card (HD
  Audio)". Tested: `tests/test_hda.sh` (ASan+UBSan, 311 checks: codec
  verbs both ways, playback formats/rates/gain/mute/pin, wrap, IOC/MSI,
  position buffer, hostile lists/buffers/CORB/RIRB, 200000 random
  accesses, snapshot cuts), fuzz target `hda` (2 min, 240 k runs, clean),
  KVM `tests/test_hda_linux.sh` (Alpine 6.6 virt: snd-hda-intel + generic
  codec, MSI; a static program sets the mixer and plays 440 Hz at 48 kHz
  and 1000 Hz at 44.1 kHz; `tests/hda_wav_check.py` finds both tones
  within 1%, RMS and purity in range), and by hand `-audio host` with the
  ALSA sink into this machine's PulseAudio null sink (8 s tone, 384000
  frames, underruns only at the start). **Never run on Windows/WHP:**
  waveOut, Windows' HD Audio driver, the manager checkbox, the MSVC
  build.
  Microphone (`-mic on|off|tone`, 0.7): the codec gained an ADC (04,
  input amp as the DAC's) and a mic jack (05, pink, rear, assoc 2), laid
  out as QEMU's hda-duplex; the vendor ID stays 1AF4:0021. The input
  stream takes 48 kHz frames from a second ring (`hda_mic_put()`),
  resampled and converted to its format; silence and an emptied ring
  while the microphone is off. The host's capture thread
  (`host_audio.c`: WASAPI, ALSA under the lite sandbox only, or a 1 kHz
  tone) is started by the sink's thread while `hda_mic_wanted()` (on AND
  the input stream running) and closes the device when it ends. HDA0
  version 2. Switches: vm.cfg `mic`, control `mic [on|off]`, the VM
  window's Devices > Microphone, the manager's Sound page. Tested:
  `tests/test_hda.sh` (586 checks, fake sine source; `tests/test_mic.c`
  capture thread with real threads, plain and TSan), fuzz `hda`,
  `tests/test_mic_linux.sh` (KVM, Alpine snd-hda-intel records the tone at
  48 and 44.1 kHz, silence after `mic off`, opened twice),
  `tests/test_vmwin.sh` and the manager self-test under Wine. **Never run
  on Windows/WHP:** WASAPI capture, the privacy refusal, Windows' HD Audio
  driver with the microphone, the menu and the manager box on Windows.
- Several disks and network cards (2026-12-19). `-drive
  FILE[,bus=ide|ahci|virtio][,media=disk|cdrom][,ro]` (`src/disk/drives.c`):
  up to 8; the first disk/CD fill `-hda`/`-cdrom`'s places, the rest the
  first free AHCI port, IDE position or virtio-blk instance (3, PCI
  00:12.0-00:14.0; `dev_virtio_blk.c` is multi-instance), serials
  `VSLOP-HD-000N`/`VSLOP-VD-000N`. `-nic user[,host][,restrict=internet]
  [,model=...]` (`net_user.c`): up to 4 cards, each with its own NAT
  instance and network (10.0.2.x, 10.0.3.x, ...), MAC ...:56, ...:57...;
  one e1000e at most. Snapshots refuse extra drives and cards (said in
  the reply). Tested: `tests/test_options.sh`, `tests/test_drives_linux.sh`
  (KVM, Alpine: vda/vdb virtio, sda AHCI, sdb IDE, sr0 AHCI CD with sizes,
  serials and contents, a write reaching the image; e1000e + virtio-net
  with DHCP on 10.0.2.15 and 10.0.3.15; host reachable only through the
  `,host` card; snapshot refused). **Never run on WHP**, nor with Windows
  guests.
- VM format 2 (2026-12-19, docs/VM_FORMAT.md): `format = 2`, repeatable
  `disk`/`net` lines, `note`, `icon`; format 1 files load unchanged, a
  newer format is refused. Tested: `tests/test_config.sh` (+ Wine), fuzz
  target `config` (also the manager's reader/writer and .vbox reader;
  found and fixed a token side effect in `mgr_parse_control()`).
- VNC (`-vnc [ADDR:]PORT[,password=FILE]`, 2026-12-19, `src/ctl/vnc.c`):
  RFB 3.8 (3.3/3.7 too), None on loopback or VNC authentication (own DES,
  checked against known-answer vectors), Raw and Hextile (solid or raw
  tiles), any true-colour format, DesktopSize, QEMU extended key events
  (scan codes) or keysyms through the `-kbd` layout, absolute pointer
  through the USB/virtio tablet or relative PS/2. Changed 16x16 tiles
  only, at most ~33 frames/s, 2 viewers. Listener before the sandbox.
  Tested: `tests/test_vnc.sh` (79 checks, ASan+UBSan), fuzz target `vnc`
  (150 s, 620 k runs, clean), `tests/test_vnc_linux.sh` (KVM, sandbox on:
  the picture over VNC equals the control port's `screen` in raw and
  Hextile; keysyms, Shift and scan codes echoed by the boot sector; an
  incremental update carries one rectangle; the same with a password;
  the refusals). Remmina is installed here but was not run (no display
  for agents). **Never run on Windows/WHP**: the Windows build compiles
  (MinGW) and names `-vnc` in its help under Wine; a Windows viewer
  against it, a guest resolution change seen by a real viewer.
- Screenshots and recording (2026-12-19, `src/host/host_record.c`,
  `rec_avi.c`, `jpeg_enc.c`, `rec_mf_win.c`, `src/core/capture.c`):
  control port `screenshot [NAME]` and `record start|stop|status`,
  `-record FILE[,fps=N][,size=WxH]`, `-capture-dir`; the VM window's View
  menu items / Right Ctrl+E and +C (Windows and SDL) and "[REC]" title mark; vslop-manager's Screenshot / Record
  buttons (over the VM's control pipe). A grabber thread renders the
  display (`display_render()`, the screenshot's source, every mode) at a
  fixed rate (default 30 fps) into the size fixed at start (letterboxed
  when the guest's mode changes), compares with the last picture, and
  passes changed ones through a pool of 3 buffers / queue of 8 to a
  writer thread; a full queue or a missed tick counts as dropped,
  unchanged ticks are repeats. Sound: a tap on the HDA output ring
  (`host_audio_tap`, every sink), placed on the host clock. Encoders
  behind `RecEncOps`: AVI 1.0 (Motion JPEG quality 80 from vslop's own
  baseline JPEG encoder + 48 kHz s16 PCM, idx1, parts at 1 GB) on both
  platforms; Windows MP4 (H.264 + AAC 192 kbit/s, Media Foundation sink
  writer, `mfplat`/`mfreadwrite` loaded from System32 when recording
  starts, software MFTs only, VFR, bitrate 0.12 bit/pixel/frame within
  0.5-20 Mbit/s), falling back to AVI. Linux has no MP4: no encoder
  library is linked and the sandbox forbids starting ffmpeg. Files:
  exclusive create, owner-only (0600 / private ACL); stops on a write
  error or under 512 MB free, finished on stop/exit/power-off. Sandbox:
  Linux adds the capture folder (and `-record`'s) to Landlock before the
  rules are fixed (the folder is made at start when `-control` is on);
  Windows unchanged (MF DLLs are System32 images; whether the H.264/AAC
  encoders run under "no dynamic code" is untested). Tested:
  `tests/test_record.sh` (stub encoder with real threads/clock: tick
  timeline, drops with a slow encoder, letterbox on resize, sound
  placement within 1 tick, write failure, free space, parts, exit, names,
  overwrite refused; the same under TSan; a real AVI read by
  `tests/avi_check.py` - RIFF/idx1/counts/JPEGs/sound length/tone
  position - and decoded by ffmpeg; `RECORD_WINE=1`: the MinGW build
  under Wine 6.0, where `MFCreateSinkWriterFromURL` fails with E_NOTIMPL
  and the AVI fallback records), `tests/test_record_linux.sh` (KVM:
  Linux writes lines to the text screen, record start/status/stop and
  screenshot over the control port, 0600 files, second start and
  overwrite refused; `-record` until the guest powers off), by hand on
  KVM: the HDA guest's 440 Hz and 1000 Hz tones recorded into the AVI 1.0
  s apart as played. `tests/test_manager.sh`'s selftest drives the
  manager's Screenshot/Record pipe calls against the stand-in. **Never run on
  Windows/WHP:** all of it - MP4 playback (Photos, VLC), Media Foundation
  under the sandbox's mitigations, the View menu and title, the
  manager's buttons, the MSVC build.
- vslop-manager's Captures window (2026-12-19, 0.3; `src/manager_capt.h`,
  `src/manager_capt_win.h`): toolbar button Captures; the VM's capture
  folder (`-capture-dir` in the extra options, else vm.cfg's
  `capture-dir`, else the VM's `screenshots`) listed newest first in a
  virtual list view (name, kind, date, size; a column click sorts), with
  96x64 thumbnails of PNG/JPEG pictures decoded by WIC from a handle
  opened without following links, made when a row is drawn, at most 200
  kept; recordings get the Record icon. Open (ShellExecute "open"),
  Rename (dialog; extension kept, taken names refused, rename by handle),
  Delete (to the Recycle Bin), Show in folder (Explorer, file selected).
  Names from the folder are filtered (`capt_name_ok()`); limits and the
  threat note in SECURITY.md "Screenshots and recording". Tested:
  `tests/test_manager.sh` - unit tests of the name rules (hostile names:
  escapes, C1, RLO, bad UTF-8, device names), Rename's check, the folder
  and sorting; `--selftest` under Wine 6.0 with sample files (two PNGs
  get thumbnails, a broken and a 20000x20000 PNG get the icon; .txt, a
  folder and an RLO name are not listed; renames, refusals, delete into
  Wine's trash), picture `build/manager-shots/captures.png`. Wine cannot
  make a symbolic link, so the link check runs only on Windows (CI's
  native selftest, when the runner may make links). **Never run on
  Windows/WHP:** all of it - the window's look, WIC on Windows, the
  Recycle Bin, Open with Photos/VLC, Show in folder.
- Large pages for guest RAM (`-mem-pages small|large|auto`, 2026-12-19,
  `src/core/mem_pages.c`; owner: an option, off by default). Linux/KVM:
  the RAM buffer 2 MB aligned + `MADV_HUGEPAGE` (THP; no privilege; THP
  "never" is explained and refused with `large`); `stat` counts the huge
  part from `/proc/self/smaps` (descriptor opened before the sandbox).
  Windows/WHP: `VirtualAlloc(MEM_LARGE_PAGES)` rounded to
  `GetLargePageMinimum()`, SeLockMemoryPrivilege enabled for that call and
  then removed from the token; no right / not enough contiguous memory are
  explained in plain words (what the right is, why an administrator, how
  to grant it, that vslop needs no admin); `large` stops on the command
  line, the window asks "start with normal pages instead?"; `auto` falls
  back with a note. Low RAM (guest 0) and high RAM (guest 4 GB, only when
  low is the full 3 GB) both start 2 MB aligned in the buffer. Config key
  `mem-pages`, vslop_mgr.py, vslop-manager Settings "Large RAM pages" +
  "Why?" (explains, offers secpol.msc). `tools/memlat` (pointer-chase
  latency, line and page patterns, bandwidth; Linux static + MinGW) to
  measure whether translation costs. Tested: `tests/test_mem_pages.sh`
  (decision, alignment, smaps count, stat line, explanations),
  `tests/test_mem_pages_linux.sh` (KVM, -m 2048: `large` gives 1302 MB of
  guest RAM in huge pages after memlat touched 512 MB; `small` none;
  memlat tables printed - this machine is a VM inside VirtualBox, so the
  numbers say nothing about WHP). MinGW build compiles. **Never run on
  Windows/WHP:** all of the Windows path - the privilege, the allocation,
  whether `WHvMapGpaRange` accepts large-page memory and whether Hyper-V
  then uses 2 MB SLAT entries (memlat answers it), the dialog, the
  manager checkbox and "Why?" button.
- Secure Boot runs on KVM and WHP (above).
- **Releases and the update check (2026-12-19, owner's decisions).**
  Channels: stable `vX.Y.Z` (normal release, after the gate), release
  candidates `vX.Y.Z-rcN` (pre-release), development builds (pre-release
  `dev`, from `bootstrap`). `.github/workflows/release.yml` (tag push or
  Run workflow with a tag name, which makes the tag) +
  `release-build.yml` (Ubuntu 24.04 Linux build, MinGW with the TPM,
  MSVC, guest tools disc, licence texts; version and hardening checks;
  zips, tarball, SHA256SUMS) + attestations + a draft release;
  `dev-build.yml` replaces the "Development build" after both CI
  workflows pass on bootstrap. A `sign` job is the hook for Authenticode
  (skipped; fails if `SIGNING` is set before a step exists).
  `tools/release_tool.py` (tag check, notes, version check, licences).
  vslop-manager: Preferences > Updates (first-start question, daily
  check, channel with warnings, Check now), the update dialog (Open
  release page / Later / Skip this version), WinHTTP to api.github.com,
  strict JSON reader (`src/manager_update_core.h`). Tested:
  `tests/test_update.sh` (JSON conformance, fields, versions, channels,
  settings), fuzz target `update` (4 million runs, clean),
  `tests/test_release_tool.sh` (+ actionlint), the manager's
  `--selftest` under Wine against a fake server on 127.0.0.1 (requests,
  channels, skip, 404, bad JSON, the 2 MB limit, status line, once a day,
  the warnings, pictures `prefs.png`, `dialog-update*.png`). **Never
  run:** the workflows themselves (they run on the first tag/push after
  the merge), WinHTTP over real HTTPS to api.github.com (Wine and real
  Windows), the dialogs on Windows, the MSVC build of the manager with
  winhttp.lib. No `v0.1.0` tag exists (checked 2026-12-19, local and
  origin): 0.1.0 was a number only.
- **Host USB devices over USB/IP (`-usbdev`, control port `usb`,
  2026-12-19; docs/USB_PASSTHROUGH.md).** vslop is a USB/IP client
  (`src/net/usbip.c`, `src/dev/usb_pass.c`); the xHCI got asynchronous
  transfers for such devices (one TD in flight per endpoint, bulk and
  interrupt both ways, Stop Endpoint's Stopped event and UNLINK),
  hot-plug on ports 3-4 (USB 2) and 5-8 (USB 3). Tested:
  `tests/test_usb_pass.sh` (the xHCI driven like a driver on the stub
  machine against `tests/usbip_fake.py` with real sockets and threads,
  ASan/UBSan, TSan where it runs: enumeration, mass storage read/write at
  high speed and SuperSpeed, stall + Reset Endpoint, bulk echo, unlink by
  Stop Endpoint, `usb list`, detach/attach at run time, snapshot refusal,
  six hostile-server cases each ending in a clean detach);
  `tests/test_usb_pass_linux.sh` (KVM: Alpine's xhci-pci + usb-storage
  read both fake disks and write one); fuzz target `usbip` (120 s, 4.7 M
  runs, clean). **Never run on Windows/WHP or against a real server:**
  usbipd-win, a real device, the Windows build's `host_tcp_connect_wait()`,
  the manager's USB page.
- **Isochronous IN over USB/IP (webcams; 2026-12-19, 0.3;
  docs/USB_PASSTHROUGH.md "Isochronous IN").** For the owner's two-camera
  UVC scanner. usb_pass keeps 8 ISO URBs x 32 packets in flight per
  stream from the guest's first doorbell, queues the packets (2 MB, at
  most 2048), and the xHCI fills Isoch TDs from the queue; drops counted
  by reason in `stat`. Tested: `tests/test_usb_pass.sh` (hostile
  isochronous replies, three reply races step by step, a fake UVC camera
  through Isoch TDs, a stalled guest's drops counted, Stop Endpoint;
  ASan/UBSan and TSan), `tests/test_usb_isoch_linux.sh` (KVM, Ubuntu's
  6.8 kernel: two fake UVC cameras, MJPEG 1280x1024 at 10 fps, captured
  at once by uvcvideo, 50 frames each without gaps, exposure, gain and an
  extension unit control set, no packet dropped; 300 frames each in a
  longer run), fuzz target `usbip` with an isochronous stream (its seed
  in the reproducer run; libFuzzer not run locally). **Run on WHP by the
  owner** (2026-12-19, the proof-of-concept build of this code):
  usbipd-win, the two real cameras (`-usbdev` twice), Ubuntu 24.04 guest
  from its installed disk: both listed by v4l2-ctl, 600 frames each at
  1280x1024 MJPEG with manual exposure 60 and gain 255, 10.00 fps, no
  timestamp or driver sequence gaps; the two streams' frames arrived
  11 ms apart on average (29 ms at most); the second camera, triggered
  in hardware by the first, works through the passthrough. So
  usbipd-win's isochronous format is the Linux stub's. **Never run:** a
  Windows guest's camera driver, other isochronous IN devices (USB
  microphones, DVB sticks), isochronous OUT (not implemented: refused),
  USB 3 isochronous devices.
- **Host USB devices in vslop-manager and `vslop start` (2026-12-19,
  drafted; docs/USB_PASSTHROUGH.md "Manager").** vm.cfg `usb-device =
  VID:PID[,serial=S][,server=127.0.0.1[:PORT]]` (manager_core.h; VirtualBox
  device filters naming one VID:PID import as such lines); at each start
  the bus ID is looked up (`src/manager_usb.h`: `usbipd state` JSON parser,
  `mgr_usb_resolve()`; `src/usbipd_win.h` runs usbipd.exe; Linux:
  `usbip_devlist()` in `src/vmlib_posix.h`) and passed as `-usbdev`;
  Settings > USB devices (`src/manager_usb_win.h`): host list, Add,
  Remove, Share (usbipd bind elevated), Attach/Detach now. Tested:
  tests/test_manager.sh (vm.cfg round trip, 38 bad lines, the parser on
  hostile input and 20000 corruptions, resolve rules; `--selftest` under
  Wine with a stand-in usbipd.exe, tests/test_usbipd_stub.c: start's
  -usbdev and notes, hang/huge/fail/garbage refused, no usbipd.exe from
  the current folder or relative PATH entries, the page, bind through
  runas, Attach/Detach now on a stand-in VM; pictures
  build/manager-shots/settings-10-usb*.png), tests/test_import.sh (the
  -usbdev words through `vslop -check-args`), tests/test_vmlib.sh (KVM:
  a usb-device line found in tests/usbip_fake.py's list and imported by
  bootdemo; Wine: vslop.exe start with the stand-in on PATH), fuzz target
  `usbipd` (90 s, 5.8 M runs, clean). **Never run on Windows/WHP, with
  usbipd-win or a real device;** the elevation prompt (Wine runs runas
  without one); services get usbdev lines only.
- **USB devices from the VM window, `vslop usb`, installing usbipd-win
  (2026-12-20, 0.4, drafted; option B - no helper process; docs/USB_PASSTHROUGH.md
  "The VM window's USB menu", "Sharing, for VirtualBox users")**. Devices
  > USB devices in the Windows VM window (`src/vmwin_usb_win.h`): fixed
  items - "Attach a shared device..." / "Detach a device..." ask the bus
  ID (checked, `mgr_usb_busid_ok()`), the click runs the machine's
  attach/detach (usb_pass) on a worker thread; a failed attach shows the
  reason cleaned, plus the share steps when the device was not shared;
  "Share a device / install usbipd-win..." prints the manual steps
  (vslop-manager's Settings > USB devices, which is not sandboxed and does
  the bind/install, or by hand). No USB controller: one greyed line. The
  sandboxed VM process never starts usbipd/winget (there is no
  `vslop.exe -usb-helper`). `vslop usb NAME [list|attach DEV|detach DEV]`
  (src/ctl/vmlib.c): list, attach by bus ID or VID:PID, detach; an unshared
  device is refused with the manual share steps, `--share` is gone.
  The manager's USB page: Install usbipd-win / Share (administrator) /
  Manual install... / Check again; usbipd_win.h holds the one copy of
  state/bind/install/the releases page. usbipd-win policies (AutoBind)
  read in its source and documented as an option, not configured. Tested:
  tests/test_vmwin.sh (under Wine: the fixed items, attach/detach through
  the stubbed usb_plug with a checked bus ID, a bad bus ID refused, a
  failed attach cleaned with the share steps, the instructions box, the
  busy and no-controller states; picture
  build/vmwin-shots/vmwin_menu_usb.png), tests/test_vmlib.sh (`vslop usb`
  unit and under Wine with the stand-in usbipd.exe: list, attach, detach,
  the unshared one refused with the steps, `--share` gone),
  tests/test_manager.sh (Install, Share, Manual install, Check again),
  tests/test_usb_pass.sh (`usb_pass_devs()`). **Never run on
  Windows/WHP:** the elevation prompt, winget, a real usbipd-win and
  device, the window's own menu loop; a policy-allowed device. Linux's SDL
  window has no menu (`vslop usb` and the control port).

Linux guests that load kernel modules crash intermittently on this
development machine because of nested KVM under VirtualBox (QUESTIONS.md
11), so module-heavy Linux tests run in CI (`tests/test_iso_boot.sh`).

Roadmap position: current focus (owner, 2026-12-15) is the path to Windows
11, seven steps at the top of docs/ROADMAP.md; steps 1-5 (memory-mapped I/O,
APIC, several CPUs, UEFI/ACPI, AHCI/display/USB/network) are done on KVM and
run on Windows with Ubuntu (2026-12-16). Step 6 is reached and the TPM half
of step 7 works: Windows 11 setup runs and passes its check with `-tpm`.
Windows 11 installs and runs (2026-12-17). Next: run this development VM
inside vslop and test from there (the stable instance + instance manager),
then SMBIOS, Secure Boot and upload speed (exits per packet); the freeze
after repeated network tests is fixed (owner, 2026-12-17). The owner tests on Windows in batches. Stage 1 (DOS) is set aside but was
tested on WHP by the bench (2026-12-17): DOS installs to and boots from a hard
disk; Alt/Ctrl combinations (BIOS shift flags, fixed by the feature agent)
and a mouse click work, re-tested 2026-12-17 13:09: Stage 1 done.

**Disk hot-plug (0.6).** `disk attach FILE` / `disk detach N` on the
control port, the VM window's Devices > Attach disk... / Detach disk and
the manager's right-click items: a raw image from the VM's folder onto
the first free AHCI port as a SATA hot-plug (PxSERR.DIAG.X/N, PxIS.PCS/
PRCS, PxCMD.HPCP on ports without hd/CD), vm.cfg's disk line added and
removed. KVM: `tests/test_disk_hotplug_linux.sh` (Alpine's ahci makes
/dev/sdb, a write reaches the image, sdb goes at detach) passed on the
first boot (2026-12-23); unit `tests/test_disk_hotplug.sh`. Never run on
WHP; storahci (Windows guests) never tried.

**AHCI flushes on the worker, the lock let go (2026-12-27).** The
owner's Ubuntu guest (kernel 7.0, AHCI, 2 vCPUs, WHP, with the flush fix)
logged `blk_mq_requeue_work hogged CPU for >10000us` more and more often.
Cause: FLUSH CACHE ran inside the guest's PxCI write, under the device
lock, for as long as the host's flush took (libata issues a FLUSH from the
requeue work once the NCQ commands before it are answered: a non-NCQ
command waits for the link to be idle, which is why it is requeued).
Measured on KVM (nested, 2 vCPUs, four parallel fsync writers on ext4):
~410 PxCI writes over 1 ms, 7-22 over 10 ms, max 134-231 ms, every one of
them a flush; non-flush writes 6 us on average. Now dev_ahci.c
ahci_flush(): FLUSH CACHE (EXT) and FUA NCQ writes go to the worker,
which flushes with the lock let go (flushing[port], Disk.unlocked_io keep
detach, snapshot save/load and disk_reopen() off the disk meanwhile):
none over 1 ms, 6.8 us average, same throughput. Unit:
tests/test_ahci_worker.sh (a host flush held open: the vCPU gets the lock,
detach/snapshot/reopen wait, a port reset drops the command; ASan+UBSan,
TSan). IDE's FLUSH CACHE still runs inside the register write (no worker
there). Never run on WHP.

**virtio-blk and NVMe I/O on workers (merged 2026-12-31).** The owner's
Linux guest on NVMe froze for about a second at each sync: requests ran
under the device lock. docs/DISK_LOCKING.md has the design and the numbers.
`tests/test_disk_worker.sh`: slow writes and flushes, resets under them,
refused flushes, every image format beside INT 13h and a second disk (ASan,
TSan). Still under the lock: AHCI's 4 MB chunks, IDE, requests that do not
use whole sectors. Never run on WHP.

**Doorbells (virtio queue notifies without an exit, 0.6.5).**
src/core/doorbell.c + each platform's thread: KVM ioeventfds, WHP
doorbell events (WHvRegisterPartitionDoorbellEvent). On by default for
virtio-blk and virtio-net since 2026-12-27; the thread looks for the next
notify for 50 us before it sleeps (without that, KVM nested, 4 KB reads at
queue depth 1 took 31 us instead of 11 through the exit), and on Linux a
device's kick() from it now wakes CPU 0. KVM (nested, vslbench64 disk
tests on a tmpfs image): 4 KB read at QD1 11.3 -> 7.0 us, one notify write
10.3 -> 6.9 us; `test_virtio_blk_linux.sh`, `test_virtio_rng_linux.sh`
(`VSLOP_DEBUG=doorbells`), `test_net_ip6_linux.sh` pass; unit
`tests/test_doorbell.sh` (+ TSan). **Never run on WHP**: the owner's
0.6.4 test build had none (off by default then), so its disk_doorbell
and net_doorbell rows were ordinary exits. The control port's `stat` says how
many are armed and counts doorbells against exits (`VSLOP_DEBUG=dbcount`
logs them).
virtio-net's default doorbell taken back (2026-12-28, the 0.6.5 pull
request): with it `NET_MODEL=virtio tests/test_net.sh` failed every
boot in 3 of 4 runs on KVM (Linux's virtio_net stalled in the 16 MB
HTTP download; the sanitizers job in CI too), with it off or on
bootstrap none; a kick() of CPU 0 after each transmit batch did not
cure it.
Found and fixed (2026-12-28, for 0.7.0): a NAT bug the doorbells' timing
brought out. A trace of the stalled connection: the guest dropped the
2537 bytes in flight (its receive buffer full) and acknowledged the old
sequence with a window of 2944; the NAT sent the 407 bytes that left and
stopped. The retransmission timer went back to snd_una but sent nothing
(only with the window at 0), the pass's output had come before the
timers, and with nothing in flight and the window open no pass was due
again. The timer now runs the output (`nu_tcp_timers()`); regression in
`tests/test_nat_persist.sh`. virtio-net's notifies are doorbells on Linux
by default again. Checked on KVM (nested): the stall reproduced in 1 of 3
runs with `VSLOP_DEBUG=doorbells` and in 5 of 9 with
`doorbells,dbnospin` before the fix; after it, 2 of 2 with `dbnospin` and
`NET_MODEL=virtio tests/test_net.sh` passed (more repeat runs wait for the
combined 0.7.0 test run). Why the guest drops data only with doorbells is
not proven: likely the NAT's sends on the doorbell thread arrive while the
guest's CPU runs on, where through an exit it was stopped. Windows keeps
them off (its slow wake, above); the NAT fix is the same code there.
