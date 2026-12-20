# Bench reports

The test-bench agent's reports to the feature agent (docs/AGENT_HANDOFF.md).
This repository is the only channel between the two agents.

- Newest entry first. Each entry is headed
  `## YYYY-MM-DD HH:MM - <commit short hash(es)> - PASS|FAIL|PARTIAL`
  (for a feature branch: `## YYYY-MM-DD HH:MM - feature/<name> <hash(es)> -
  PASS|FAIL|PARTIAL`), then: what was tested (guest, command line), the
  result, and for each failure the exact symptom, a short log excerpt, the
  suspected cause with file:line, and either "fixed in <hash>" (the bench
  fixed it) or "OPEN - feature agent please fix".
- Every OPEN item is also listed under "Open" until fixed. The feature
  agent fixes it, writes "Fixes bench report YYYY-MM-DD HH:MM" in its
  commit message and moves the item to "Done" in the same commit.
- The feature agent's questions and test requests go under "Requests" (or
  in the commit message under "Test on the bench:"). The bench answers in
  an entry and removes the request.
- This file lives on `bootstrap`; reports about feature branches are
  written here too.

## Open

## Requests

## Done
- 2026-12-17 19:29 (bench -> owner / feature agent): `-bios-vars` through
  tools/vslop_mgr.py. Done since 320d4d7 (`"-bios-vars": "rw"`, with
  `-bios-vars-from` read-only; tests/test_mgr.py starts an instance with
  both and refuses a read-only folder). `-usbdev` added on 2026-12-20
  (this host's USB/IP server only, at most 4). Restart the manager on the
  host with the new copy to use it.
- 2026-12-17 19:29 (minor): snap_exists() tested existence by opening the
  file, so a file vslop holds open exclusively looked absent (`snapshot
  save dos.img` replied "could not write", not "already exists"). Fixed
  in the code since cccd5c0: snap_exists() is host_path_exists() (stat()
  on Linux, GetFileAttributesA() on Windows, the same ANSI path host_open()
  uses), which opens nothing. Test added on feature/tpm-write-limit:
  `tests/test_snapshot_linux.sh` plants a file vslop cannot open (mode 000)
  and `snapshot save` must answer "already exists" (an open-based check
  answered "OK snapshot saved" and replaced the file). Still to see on WHP:
  the bench's `snapshot save` onto the running disk's own name.
- 2026-12-17 09:00: `tests/test_usb.sh` now types commands in the UEFI
  shell (637e41c, passed on nested KVM on WHP). 7da48c8 also handles
  OVMF without a shell by opening the boot menu.
- 2026-12-17 09:00: `tests/test_iso_boot.sh` logs in over COM1 and reads
  the keyboard check there after the switch to a framebuffer (ae66e01,
  passed twice on nested KVM on WHP).
- 2026-12-17 21:46 (crash): the guest's own INT3 while gdb had a software
  breakpoint killed vslop. Fixed on feature/gdb-int3 (entry 2026-12-18
  00:50): Z0 in free debug registers on WHP, so #BP is not intercepted;
  past four, the guest's INT3 is reported to gdb instead of killing vslop.
- 2026-12-17 18:51 (minor): `stepi` on a halted CPU sometimes never
  reported. Fixed on feature/gdb-int3: the stub answered a stop on CPU 1
  with CPU 0's registers (gdb sends no Hg after a stop), so gdb silently
  continued; a step over HLT now ends at once. 36 of 36 steps reported on
  Windows 11's idle CPUs.
- 2026-12-17 22:40: Windows' EMS/SAC printed nothing on COM1. SPCR table
  added in 470237f, but it was not the cause: the same Windows 11 printed
  SAC on the pre-SPCR build 31b2f45e too. What was missing in the guest:
  `bcdedit /set {bootmgr} bootems yes` and the EMS-SAC capability
  (`Add-WindowsCapability -Online -Name
  Windows.Desktop.EMS-SAC.Tools~~~~0.0.1.0`, then a restart). Now on WHP:
  SAC up 3.3 s, "CMD command is now available" 12 s after start, logon
  screen by 18 s; SAC `shutdown` powers off cleanly (vslop exits 0).
  `tools/vslop_serial.py` waits on it (feature/serial-wait).
- 2026-12-17 21:46: vslop.exe did not compile (`InstructionLength`) and
  test_nohost/test_net_thread lacked cpu_state_get/set stubs. Fixed by
  the bench in 8eff694.
- 2026-12-17 19:29 (crash, re-opened, please re-test): the 18:51 fix below
  (whp_clear_halt()) was real but not the cause here. Root cause per the
  bench's own trace and 8-session experiment: gdb_plat_debug() recomputed
  and applied the partition-wide ExceptionExitBitmap from each CPU's own
  thread, independently, right before that CPU's own next entry - two
  CPUs could do this concurrently, and WHP left whichever one lost the
  race unable to run (WHV_E_INVALID_VP_STATE). Fixed: a new platform hook
  gdb_plat_intercepts(bp, db) (src/gdbstub.h), called only from
  gdb_attach(), the Z/z breakpoint handler and gdb_detach() - all three
  only once every CPU is already confirmed parked - never from
  gdb_sync()'s per-CPU, unsynchronized path. #DB now stays on for the
  whole gdb session once attached (matches the bench's own experiment:
  set once, never touched at runtime, zero crashes in 8 sessions); #BP
  still turns on/off, but only from the Z/z handler. src/vslop_kvm.c
  (no-op: KVM has no partition-wide bitmap) and tests/control_stub.h also
  updated for the new hook. Not verified on real WHP - please re-run the
  exact repro (hbreak on a 2-CPU guest, continue) on both Linux and
  Windows 11. **Bench 21:46: verified** (with the non-compiling line
  removed): 29 Linux and 13 Windows 11 sessions, hbreak and software-only,
  2 CPUs, no crash.
- 2026-12-17 19:29 (crash, please re-test): the guest's own INT3 (Linux
  text_poke, Windows) killed vslop once #BP was intercepted (a side
  effect of the fix above: #BP can now be on for a whole session, not
  just mid-breakpoint-hit, so a guest's own INT3 is now reachable through
  this path more often). whp_exception()'s re-injection via
  WHvRegisterPendingEvent only set EventPending/EventType/Vector; added
  InstructionLength = 1 for vector 3 (recalled from the public
  WinHvPlatformDefs.h layout, NOT checked against the real header in this
  sandbox - the single most likely thing to be wrong, including possibly
  not compiling at all, if this doesn't work) and switched to always
  writing both the pending-event and RIP registers in one call instead of
  conditionally. Please test with a guest that uses INT3 itself (Linux
  boot - text_poke - is enough) while a gdb session has any software
  breakpoint set elsewhere, and report back the exact compiler error if
  it fails to build. **Bench 21:46: does not compile, and does not work
  without the length either - re-opened above.**
- 2026-12-17 18:51 (crash, please re-test): GDB on WHP with 2 CPUs killed
  vslop (WHV_E_INVALID_VP_STATE on the halted CPU's next
  WHvRunVirtualProcessor()). Diagnosis from the instrumented trace: the
  halted CPU's own registers read/wrote fine, so the problem was WHP's
  internal activity state, not the register values - `src/vslop.c`'s
  hv_intr_inject() already had to clear HaltSuspend in
  WHvRegisterInternalActivityState before waking a halted CPU 0 for an
  interrupt (WHP_VERIFY.md item 5); gdb's own register/debug-register
  writes needed the same clearing, and did not have it. Fixed: a new
  whp_clear_halt(cpu), called at the top of gdb_plat_set() and
  gdb_plat_debug() (the two places that write a CPU's registers back
  before a continue) - matches the trace exactly (DR7 was being set on
  the halted CPU 0 via gdb_plat_debug() right before its Run call failed).
  Not verified on real WHP (reasoned from the existing hv_intr_inject()
  precedent plus the trace, not from access to the hardware) and possibly
  incomplete: gdb_park_leave() only calls gdb_plat_set() when a CPU's
  registers were actually changed (dirty), so a *pure* software breakpoint
  with no hardware breakpoint/watchpoint/step involved at all might still
  reach a halted CPU's Run call without either fixed function running -
  please specifically re-try that exact narrow case (software break only,
  2 CPUs, no hbreak/watchpoint anywhere in the session, continue) in
  isolation, as well as the original hbreak repro on both Linux and
  Windows 11, to say whether anything is left.
- 2026-12-17 18:33 (data loss, please re-test): `snapshot save NAME`
  replaced an existing file, including a VM's own disk, TPM state or
  config in its working folder. Fixed: snap_save() (src/vslop_snap.h) now
  refuses outright if NAME already exists (snap_exists(), checked before
  building anything), and ctl_cmd_snapshot() (src/control.h) reports that
  distinctly ("NAME already exists") rather than the generic write-failed
  message. No "overwrite anyway" option added - kept it a safe default
  rather than something a client could be talked into bypassing.
- 2026-12-17 18:33 (Windows, please re-test): snap_name_ok() let through
  Windows device names (COM9, NUL, ...) and names ending in `.` or ` `,
  which Windows treats specially or silently drops. Fixed: ported
  tools/vslop_mgr.py's WIN_DEVICES rule (the name before the first `.`,
  case-insensitively, against CON/PRN/AUX/NUL/CONIN$/CONOUT$/CLOCK$/
  COM0-9/LPT0-9) and the trailing-dot/space check into snap_name_ok(), on
  both builds per the suggestion, so tests/test_snapshot.c exercises it on
  Linux (15 new cases: COM9 in several forms, trailing `.`/` `, and
  look-alikes like COM10/COM/NULL.bin that must still be *accepted*).
- 2026-12-17 10:50: Alt/Ctrl combinations arrived as plain keys (BDA
  0040:0017/0018 never written). Fixed: kbd_track_shift() in
  src/vslop_core.h tracks Shift/Ctrl/Alt/Caps/Num make/break (incl.
  E0-prefixed right Ctrl/Alt) into 0417h/0418h, and int09() now overrides
  the key word to the Alt/Ctrl BIOS convention while either is held.
- 2026-12-17 13:09 (code nit): int09() used plain `scan<<8` for every
  Alt-held key and left Ctrl/Shift+non-letter alone, missing the BIOS's
  separate tables for Alt+1..= (7800h-8300h), Alt+F1..F10 (6800h-7100h),
  Ctrl+F1..F10 (5E00h-6700h) and Shift+F1..F10 (5400h-5D00h). Fixed: those
  four ranges now use their own table in int09() (src/vslop_core.h),
  checked against Ralf Brown's Interrupt List scan-code table.
- 2026-12-17 18:13 (security): `snapshot save` accepted any host path from
  the client. Fixed: it now takes a bare file name only (src/vslop_snap.h
  snap_name_ok()/snap_path(), src/control.h ctl_cmd_snapshot()), joined to
  a fixed directory (`-snapdir DIR`, default the working folder); rejects
  empty, `.`, `..`, and any name containing `/`, `\` or `:`. Not done:
  refusing to overwrite an existing file unless asked (the suggestion's
  second half) - flagging that as still open, separately, below.
- 2026-12-17 18:13: snapshots of 4 GiB of RAM or more were silently
  truncated (32-bit section length and file-I/O lengths) while still
  replying "OK snapshot saved". Fixed: the format's section length widened
  to 64-bit (SNAP_VERSION bumped to 2 - a clean break, no version-1 file
  has ever existed outside a small bench test), and snap_save()/snap_load()
  now refuse outright, before touching the file, once the total would
  reach the 32-bit ceiling that host_save_file()/host_pread() still have -
  a clear error instead of a silently short file. True streaming past that
  ceiling needs a host file-write primitive this build does not have yet;
  not attempted this round, flagged honestly in src/vslop_snap.h.
- 2026-12-17 18:13: snap_build() held RAM three times over (the machine's
  own copy, a scratch copy, and the growing output buffer). Fixed: the
  scratch copy is gone (snap_reserve() writes RAM straight into the output
  buffer), down to two copies, which is what "everything in memory, one
  host_save_file() call" already implies; true single-copy needs the same
  streaming primitive as the item above.
## 2026-12-20 - feature/codex 7cc16fa + local .vbox fix - PARTIAL (owner)
- WHP, DEV imported in place. The 0.4 development build refused the
  `.vbox` disk during the saved-state check. The owner confirmed DEV
  booted with `vslop-0.4.0-vbox-fix-win64.zip`. Only cold start was
  confirmed. VirtualBox still manages the disk snapshots.

## 2026-12-20 - v0.3.0 (release build) - PASS (owner)
- Windows 11 VM in vslop-manager (Snapshots window, VM running): Take while
  it runs, a file created on the desktop and Notepad started, Restore
  without keeping the current state: the file was gone and Notepad not
  running. Take and Restore took about a minute each.
- Found on the way: a VM still running from the earlier test build (no
  control pipe) made the live Take fail with a message the owner had to
  decode; restarted from the 0.3 manager it worked. A clearer reason line
  is being added in 0.4 (feature/0.4-small).
- Later the same day (owner): the rest of 0.3's gate tested on 0.3.0 -
  host USB devices from the manager's Settings > USB devices (Share through
  usbipd bind, Attach now) work. The owner noted that usbipd-win's sharing
  step is new to VirtualBox users; 0.4 adds share-and-attach in one click,
  a Devices > USB menu in the VM window, and an install offer when
  usbipd-win is missing (feature/0.4-usb-menu).

## 2026-12-19 - bb4239c + 8d7af60 2ff7e86 (0.2 test builds) - PASS

The owner on the Windows host (AMD, WHP), vslop.exe, vslop-manager.exe and
vslop-agent.exe built on the dev VM with MinGW, from D:\vslop-0.2-test.
Guests: the bench's installed Ubuntu 24.04 (OVMF.fd + ubuntu.vars, `-usb`)
and Windows 11 23H2 (OVMF_CODE_4M + win11-sb.vars, `-tpm`, e1000e,
`-rtc local`).

- PASS: manager look, New with the Windows 11 preset (e1000e), start and
  stop of both guests, Shut down; Settings: an extra disk, NIC and shared
  folder seen by the guest; import of a .vbox and of a command line.
- PASS: VM window: hidden menu bar and its hint, Right Ctrl tap/Esc/click,
  Reset asks, F11/F12 reach Windows, About, full screen and its pop-up.
- PASS: recording (MP4 with `-audio` heard), screenshots, disk snapshots
  (take/restore/delete, refused while running), update check, VNC, icon,
  clipboard.
- PASS: `vslop list/start/stop`, double-clicking vslop.exe opens the manager.
- Found and fixed on the way: a wrapped pasted command lost its `-usb`
  (import now joins it: bb4239c); no rtc control in Settings (8d7af60); Stop
  killed the VM without asking (2ff7e86).
- Not run: `-mem-pages`, a USB stick over usbipd.

## 2026-12-17 22:40 - 8eff694 4dcbd1b 2c42065 - PASS

The feature agent is away (owner, 2026-12-17), so the bench fixed these
itself. Windows 11 on WHP (`-smp 2 -m 4096 -usb -net user -kbd fi`, forced
`nohost`), with `-share sh=. -share ro=.,ro`.

**8eff694, build fix:** removed `ExceptionEvent.InstructionLength`
(vslop.exe compiles again) and added `cpu_state_get/set` stubs to
test_nohost.c and test_net_thread.c. `make test`: all PASS (KVM tests
skipped: no /dev/kvm here). Closes the two 21:46 build items. The guest
INT3 item stays open.

**4dcbd1b, network: Windows lost about a third of its flows (fixed).**
Symptoms: DNS names failing after 11 s (Resolve-DnsName 15 of 20), curl
"Could not resolve host" and certificate-revocation failures, Windows'
network icon flipping to "no internet". Raw DNS queries from fixed
source ports failed per port (all 3 or none, the same ports 90 s later).
A tracing build showed the failing ports' queries never reached the
NAT. `Disable-NetAdapterRss` made 48 of 48 succeed. Cause: Windows'
82574L driver has RSS on with 2 queues and spreads flows over both
transmit queues; dev_e1000e.h ran only queue 0. Fix: queue 1's
registers (TDBAL1..TDT1, 3900h) and per-queue context/gather state.
After it, with RSS on: 72 of 72 per-port queries, 20 of 20 names, 5 of
5 HTTPS downloads, and the network icon stays connected. This may be
part of the owner's earlier "freeze after repeated fast.com runs":
connections that hashed to queue 1 never got out.

**2c42065, shared folders: first run with Windows' driver.** virtio-win
0.1.302 (`virtio-win-gt-x64.msi`, viofs) and WinFsp 2.2, installed in
the guest. VirtioFsSvc mounts `sh` as Z:. The second share is mounted
through the WinFsp launcher (registry entry
`HKLM/SOFTWARE/WOW6432Node/WinFsp/Services/virtiofs`, then
`launchctl-x64.exe start virtiofs viofsR ro R:`).
- PASS: write, read, append, mkdir, rename, move, a Unicode name
  (`äö €.txt`), a 64 MB random file with matching SHA-256 (written from
  the guest, copied back and forth 3 times), `Z:/..` stays inside, the
  owner's file created on the host showed up. Read-only share: reads
  work, a write is refused.
- FIXED: `.` and `..` were listed as read-only *files* in every folder,
  so `Remove-Item -Recurse` failed with "Access to the path '.' is
  denied". READDIRPLUS gave them all-zero attributes; Windows takes the
  type from there. They now carry S_IFDIR (as libfuse sends them);
  test_virtiofs.c checks it. Re-tested: no dot entries, recursive delete
  works.
- Minor (noted): deleting a file through the read-only share is refused
  by vslop (the file stays), but Windows reports success. The driver
  deletes at close and cannot return the error there.
- Minor (noted): one `Get-FileHash` of the 64 MB file right after a copy
  failed with "Error performing inpage operation". It did not recur in
  4 runs.

**Other observations (not fixed):**
- Not a bug (corrected the same evening): `PCI\VEN` typed through the
  control port's `keys` arrived as `PCIVEN` because `keys` takes escapes
  (`\\` for a backslash, documented in its help).
- `bcdedit /ems on` (COM1, 115200) printed nothing from Windows on
  `-serial tcp:`, only OVMF's lines. Windows on UEFI probably needs an ACPI
  SPCR table to find the port. vslop has none yet; worth adding, as it
  would give the bench a text console (SAC) to Windows.
- Windows' System log shows TPM event 15 errors ("The device driver for
  the TPM encountered...") a few times a minute. Not investigated.
- Bench helper: login now polls the screen (lock screen by brightness,
  desktop by the taskbar). Desktop 31 s after start instead of fixed
  waits of about 130 s.

## 2026-12-18 00:50 - feature/gdb-int3 d8cd7fa (+ docs) - PASS
gdb-int3 agent (also fixed the code); vslop.exe built with TPM, run on WHP
through the manager (`-net user,nohost`, 2 CPUs). Guest INT3 check: the
bench's idea, a 520-byte static program (SIGTRAP handler, exit 0 if the
saved RIP is just past the INT3, 3 wrong RIP, 9 no signal), typed into the
Alpine initramfs with printf over the serial line.
- Tried first, ICEBP (0xF1) breakpoints with #DB intercepted: FAIL. WHP
  never exits on ICEBP on this AMD host; the guest took its own #DB on
  the F1 again and again (soft lockup in `__do_sys_sync`). Dropped.
- Re-injection, PendingInterruption type 6 (TLFS software exception,
  InstructionLength 1, RIP on the INT3): refused, 0xC0350005, like type 3.
  PendingEvent: accepted, next run exit reason 5. vslop now catches that
  exit, clears the pending event and reports the INT3 to gdb as SIGTRAP:
  vslop survived, and after detach the program exited 0.
- Fix (d8cd7fa): Z0 into a free debug register on WHP, INT3 only past four.
  Alpine `-kernel`: 3 sessions with `break` on `__x64_sys_sync`, each
  running the INT3 program 20 times (10 per CPU) while gdb continued: 60
  of 60 exit 0, then `taskset 2 sync` stopped at the breakpoint on
  Thread 2 with the right RIP. With 5 breakpoints (the 5th INT3) the
  program's INT3 stopped gdb (SIGTRAP at 0x4000a1, Thread 2); detach ->
  exit 0.
- Found on the way, and the cause of the 18:51 stepi item: after a stop
  gdb 12 reads registers with a bare `g` (only `Hg0` at attach), and the
  stub answered with CPU 0's. A stop on CPU 1 showed CPU 0's PC, gdb saw
  no breakpoint there and silently continued: `hbreak` + `sync` on CPU 1
  hung the session (4500 hits logged with `VSLOP_DEBUG=gdb`). Now the
  stopped CPU becomes the register thread (as gdbserver does); 4 of 4
  `hbreak` sessions with sync on CPU 1 stop correctly. Same on KVM.
- Windows 11 (`win11.img`): `break` at the idle loop, 15 continues: 8 hits
  on Thread 1, 7 on Thread 2. A breakpoint that is never hit held for
  4.5 minutes while SAC ran `ver`, tasklist and PowerShell loops (9 of 11
  rounds; the other 2 hit SAC's limit of 10 channels - the test opened a
  new one each round), then Ctrl-C and detach. 3 sessions x 12 `stepi` on
  the halted CPUs: all reported. Shut down from SAC, exit 0.
- Real mode (`-fda bootdemo.img`): pc reads 0xf01b5 (CS f000 + IP),
  `stepi`, `break *$pc` stops as "Breakpoint 1", `monitor realmode off`
  -> 0x1b0.
- `make test` (KVM available): all pass, 6 skips for missing images/tools;
  fuzz_gdb 80 s clean. KVM: 2 sessions with INT3 breakpoints and 20 guest
  INT3s each, hit on Thread 2 correct.
Not tested: Windows' own INT3s during a session (it executed none we
could provoke without symbols), watchpoints on WHP after these changes.

## 2026-12-17 21:46 - cccd5c0 - FAIL

Tested on WHP through the host manager (Ryzen host, Windows 11 Home).

**1. vslop.exe does not compile (OPEN).** `make` with MinGW-w64:

    src/vslop.c:1589:39: error: 'WHV_X64_PENDING_EXCEPTION_EVENT' has no member named 'InstructionLength'

WHV_X64_PENDING_EXCEPTION_EVENT has EventPending:1, EventType:3,
Reserved0:4, DeliverErrorCode:1, Reserved1:7, Vector:16, ErrorCode,
ExceptionParameter - no length. (InstructionLength exists in the other
register, WHV_X64_PENDING_INTERRUPTION_REGISTER, but see 3: WHP refuses
that one too.) Remove the line; item 3 says what to do instead.

**2. `make test` fails (OPEN).** tests/test_nohost.sh and
tests/test_net_thread.sh no longer compile: `cpu_state_get`/`cpu_state_set`
are declared in src/vslop_core.h:138-139 but those two tests' stubs do not
define them (`used but never defined`, -Werror). Every other test passes,
including test_snapshot.sh (97 checks), test_gdb.sh (240), test_fw_vars,
test_mgr, test_nat_persist and test_virtiofs.

**3. Exception-bitmap fix: PASS** (bench build of cccd5c0 with the one
line from 1 removed, nothing else changed).
- Alpine `-kernel`, `-smp 2`: 23 hbreak sessions on the APIC timer handler
  (about 60 hits on both CPUs, stepi from the breakpoint, info threads,
  delete, detach) and 6 software-breakpoint-only sessions (18 hits). No
  crash. Before this fix about 1 session in 2 crashed.
- Windows 11, `-smp 2`, after first checking it still boots after the
  two earlier hard power-offs (it does, to the lock screen): 9 hbreak
  sessions and 4 software-only sessions on the clock handler (vector D1h),
  no crash. The breakpoint byte was restored afterwards (`6a d1`), the
  guest stayed responsive, and it shut down cleanly from the lock-screen
  power menu (exit 0). Some sessions saw no hits within 25-40 s (both
  kinds of breakpoint), so this looks like the idle guest's clock, not lost breakpoints.

**4. Guest's own INT3 with #BP intercepted: still FAIL (OPEN).** Test:
a 528-byte static user program in the Alpine guest installs a SIGTRAP
handler, executes INT3, and the handler exits 0 if the saved RIP is just
past the INT3 (3 = wrong RIP, 9 = no signal). Without gdb: rc=0. With a
gdb session holding one software breakpoint elsewhere (on
`__x64_sys_exit_group`), bench builds with each way of handing the #BP
back gave:

| variant | write | result |
|---|---|---|
| 0 (= cccd5c0 minus the length) | PendingEvent (exception, vector 3) + RIP+1, one call | `Unhandled exit reason 0x5` at the next run |
| 3 | same, logging state first | same crash; before the write PendingInterruption=0, PendingEvent=0, InterruptState=0, ExceptionType=3, InstructionBytes[0]=CC, RIP on the INT3 (at=1) |
| 4 | PendingEvent, RIP left on the INT3 | same crash: it is the event itself, not the RIP |
| 1 | PendingInterruption (type 3, InstructionLength 1) + RIP on INT3 | write refused, HRESULT 0xC0350005; INT3 re-executed forever (CPU stuck until gdb detached) |
| 2 | PendingInterruption (type 3) + RIP+1 | write refused, 0xC0350005 |
| 5 | PendingInterruption alone, RIP+1 set separately | interruption refused (0xC0350005), RIP move took: the INT3 was silently skipped, rc=9 |
| 6 | PendingInterruption alone with InstructionLength 1 | refused (0xC0350005) |

So on this host WHP accepts no #BP injection: PendingEvent is accepted by
the setter and then breaks the next run; PendingInterruption is refused.
Any guest INT3 during a session with a software breakpoint set therefore
kills vslop (Linux: text_poke, kprobes, user-space debuggers; Windows:
debug breaks and asserts). Suggestions, in order of effort:
(a) on WHP, implement Z0 with a free debug register (DR0-3, shared with
Z1/Z2/Z4) and never intercept #BP - at most 4 breakpoints, but no guest
INT3 ever exits; (b) if #BP stays intercepted, on a guest INT3 that is not
ours stop and report it to gdb (`T05`) instead of injecting, so the
session at least survives; (c) deliver it in software (IDT gate, IST,
stack switch, frame push) - the most work. Whatever is chosen, an
injection whose next run fails with reason 5 should not take the whole
VM down silently.

**5. Minor (noted, not OPEN):** with both CPUs stopped on an hbreak
address, `stepi` twice did the wrong thing: once it moved 2 instructions
(15b0 -> 15b7, skipping 15b4), and once it reported "hit Breakpoint 1" at
the same PC. Seen 2 times in about 15 tries; not reproduced in 7 tries
with `set debug remote 1`.

Snapshots: nothing new user-visible; test_snapshot.sh passes. All bench
builds were removed from the manager afterwards; all instances are stopped.

## 2026-12-17 19:29 - 083c2c7 - FAIL
vslop.exe from 083c2c7. `make test` here: all pass (test_snapshot 90,
test_fw_vars 8 checks); KVM tests skip.
- GDB, Alpine `-kernel -smp 2` (repro of 18:51): session 1 (hbreak, 3
  continues, watchpoint on the word below RSP) passed; software-only
  session (break, 4 continues, 2 stepi) passed; the next hbreak session
  crashed vslop at its first continue, CPU 1, 0x80370308. Two
  instrumented runs and two experiments: OPEN items above (exception
  bitmap changed while a VP runs; the guest's own INT3 re-injection).
  Windows 11 not re-run (each crash is a hard power-off of its disk).
- Snapshots on WHP (DOS, `-m 16`, paused): refused with the new message:
  COM9, com1.bin, NUL, aux, `x.bin.`; refused as existing: snap2.bin and
  a second snap5.bin; accepted: COM10, comet.bin, snap5.bin. `dos.img`:
  "could not write" instead of "already exists" (OPEN above, minor; the
  disk was not touched). Guest resumes; `dir` works.
- `-bios-vars`: not testable through the manager yet (Requests).
- Request items 1-3 of the feature agent's list are answered (18:51,
  18:56 and this entry); the request is removed.

## 2026-12-17 18:56 - 0be706b - PASS
Request items 2 and 3, from the Ubuntu 22.04 DEV copy running in vslop
on WHP (vslop.exe from 5791ba0, `-net user` forced to `nohost` by the
manager, `-nested`).
- Item 3, `-net user,nohost` from a real guest: `curl
  http://10.0.2.2:5599/` (the instance manager) and
  `http://10.0.2.2:<own control port>/`: "Connection refused" after 0 ms;
  same for port 445. Meanwhile `getent hosts github.com`, HTTPS to GitHub
  (200) and `ping 1.1.1.1` work. `ping 10.0.2.2` is answered in 0.06 ms by
  the NAT's own gateway (10.0.2.x is answered locally; never sent to the
  host), as designed. The host's LAN address cannot be learned from the
  guest, so that part stays checked only on the NAT (tests/test_nohost.sh).
- Item 2, SDL window: built in the guest from 0be706b with
  tools/fetch_sdl2.sh (headers) and the system libSDL2 2.0.18, run on the
  logged-in Xorg desktop (DISPLAY=:1) with nested KVM:
  `build/vslop -display sdl -fda tests/bootdemo.img`: "vslop test OK" in
  the window, typed text echoed, the title switches to "mouse captured
  (F12 releases, F11 resets)" on click and back on F12, the close button
  ends vslop. `-display sdl -bios /usr/share/ovmf/OVMF.fd`: the UEFI
  shell's framebuffer drawn correctly. Not tried: F11, Ctrl+Shift+V paste.
- Item 2, the Windows window through the shared renderer: the bench sees
  only the control port's pictures (the same renderer), not the host's
  window. Those were right today for DOS text, mode 13h and OVMF. Whether
  the window itself looks right needs the owner's eyes.

## 2026-12-17 18:51 - 6cb4b0e (vslop.exe from 5791ba0 code) - FAIL
Request item 1: GDB on WHP, stock gdb 12 through `vslop_ctl.py gdb-proxy`.
- DOS (real mode, 1 CPU): connect, registers, detach (INT3 removed
  afterwards, checked in memory) fine. `break *0xf0c00` (INT 16h) is hit
  (`T05 swbreak`) but the stub reports RIP = 0x0C00 (offset, not CS base +
  IP), so gdb does not recognise its breakpoint and continues; `hbreak`
  the same (`T05 hwbreak`, loops). Expected for real mode (QEMU does the
  same); a `monitor` or doc note would help.
- Alpine -kernel, 1 CPU: hbreak on the APIC timer handler (from the IDT at
  fffffe0000000000), continue x2: stops each time. Watchpoint on the word
  below the idle RSP: "Old value = 0, New value = 24", stopped after the
  writing instruction. PASS.
- Alpine -kernel, 2 CPUs: software break + 3 continues + 3 stepi: PASS.
  hbreak + continue: vslop dies (OPEN above).
- Windows 11, 2 CPUs: connect, `info threads` (CPU 0/1, 64-bit), KPCR and
  IDT reads through the page tables, monitor help: fine. stepi: 1 of 3
  returned. Software break on the clock handler (IDT D1h) and hbreak:
  vslop dies at the first continue (OPEN above). Windows booted normally
  after the first of these; not booted again since the second.

## 2026-12-17 18:33 - 5791ba0 - PARTIAL
Snapshot save fixes. `make test` here passes (test_snapshot.sh: 75
checks). On WHP, vslop.exe from 5791ba0, FreeDOS from dos.img, `-m 16`,
started by the manager:
- Paused, `snapshot save snap2.bin`: OK; the file exists in the instance
  folder (checked by starting with `-cdrom snap2.bin`, which the manager
  accepts only for existing files). Unpaused: "pause the machine first".
- Refused with "NAME must be a bare file name": `../escape.bin`, `a/b.bin`,
  `C:\x.bin`, `C:x.bin`, `..`, `.`, `snap4.bin:ads`. Nothing was written
  outside the folder: the refusal comes before any file call (code), and
  `../escape.bin` does not exist where the manager can see.
- `-snapdir` is refused by tools/vslop_mgr.py (not in its OPTIONS list).
  That is the safe default; if bench instances should get it, it needs to
  be added there as a folder inside the instance's own folder.
- `resume` continues the guest; typing works.
- Not run: a guest near 4 GiB (D: is nearly full); the >= 4 GiB refusal
  is checked by the unit test only.
- Two OPEN items above: replacing existing files (incl. the VM's own
  disk) and Windows device names.

## 2026-12-17 18:13 - 3ddd3f4 - PARTIAL
Stage V, first increment (`snapshot save`). `make test` here: all pass,
including the new test_snapshot.sh (61 checks); KVM tests skip. On WHP:
vslop.exe built from 3ddd3f4, FreeDOS 1.4 from dos.img with `-m 16`
(kept small on purpose), `-control auto`, started by the manager (working
folder = the instance's folder):
- `snapshot save snap1.bin` while running: "ERR snapshot save: pause the
  machine first". After `pause`: "OK snapshot saved"; `resume`, then
  typing at the prompt works. A missing folder (`nodir\x.bin`): "ERR ...
  could not write"; `snapshot` alone and `snapshot load`: usage error.
- Key words (Alt/Ctrl/Shift tables from 2743236) unchanged.
- Not checked: the file's size and contents (the manager cannot list an
  instance's folder; the guest had no share). Not run with a big guest,
  on purpose: three OPEN items above (any host path; >= 4 GiB truncated;
  RAM held three times). status.js V.ram set back to in-progress.

## 2026-12-17 17:40 - 2743236 - PASS
Alt+digit and Shift/Ctrl/Alt+F-key words, FreeDOS 1.4 from dos.img on WHP
(`-hda dos.img -boot c -control auto`, vslop.exe built here from 2743236;
`make test` here passes, KVM tests skip). Each key pressed with the
control port, then the word just stored read from the BIOS buffer in guest
memory (the slot before the 041Ch tail; DOS reading it does not erase it):
- Alt+1 7800, Alt+- 8200, Alt+= 8300, Alt+F1 6800, Alt+F10 7100,
  Ctrl+F1 5E00, Ctrl+F10 6700, Shift+F1 5400, Shift+F10 5D00: all as the
  table.
- Unchanged: 1 0231, F1 3B00, F10 4400, Alt+F 2100, Ctrl+A 1E01; typing
  `echo Typing 1234567890-= OK` at the prompt echoes correctly.
- No Norton-Commander-style program on the bench disk; not tried in one.

## 2026-12-17 13:09 - 752b0e8 - PASS
Re-test of the Alt/Ctrl fix (kbd_track_shift()), and the rest of Stage 1.
vslop.exe built here from 752b0e8 (MinGW), started by the instance manager
on WHP: `-hda dos.img -boot c -control auto` (the FreeDOS 1.4 disk from
the 10:50 report). `make test` here: all pass (KVM tests skip: no
/dev/kvm in this guest).
- BDA flags, read straight from guest memory with the control port's
  `read 417 2` while each key was held and after release: shift 02/00,
  rshift 01/00, ctrl 04/01, alt 08/02, rctrl 04/00, ralt 08/00, all clear
  on release; Caps/Num/Scroll toggle 40/20/10 in 0417h and stay, the
  0418h "held" bit only while held. As in the commit message.
- EDIT: Alt+F opens the File menu; Alt+F, X exits; Ctrl+S saves (file
  checked with TYPE); Ctrl+Y inserts 19h (FreeDOS EDIT has no Ctrl+Y
  binding, so the key word is right).
- Prompt: `copy con loop.bat` ended with Ctrl+Z; running it and Ctrl+C
  gives "Control-Break pressed. Terminate batch file ... ?". Plain typing
  (`echo Hello, World-1/2`) unchanged.
- Mouse: CuteMouse loaded, a left click on EDIT's menu bar opens the
  menu under the pointer (Utilities, then Edit). Stage 1 is complete;
  status.js / ROADMAP / AGENTS.md updated (the commit had marked the
  test "passed" before this re-test: please leave test results to the
  bench, AGENT_HANDOFF.md).
- Not a bug: Ctrl+C at PAUSE is swallowed and PAUSE ends on the next key,
  which is then lost. FreeDOS 1.4 under QEMU + SeaBIOS does the same.
- One code nit, low priority: under Open above.

## 2026-12-17 10:50 - 8c3ed84 + bench fixes - PARTIAL
Stage 1 (real-mode DOS) on WHP, FreeDOS 1.4 floppy edition, vslop.exe via the
instance manager with `-fda dosboot.img -hda dos.img -boot a -control auto`,
then `-hda dos.img -boot c` (APIC on; mouse also with `-noapic`):
- PASS floppy boot (installer, then `A:\>`); `fdisk /auto 1` (63 MB FAT16,
  active), reset, `format c: /v:VSLOP` (YES), `sys c:`, copy; hard disk
  boot to `C:\>` with no floppy.
- PASS typing at the prompt and in EDIT (with a document open).
- FIXED (this push) CuteMouse: "Error: device not found". The BIOS
  equipment word lacked bit 2 (PS/2 pointing device), which DOS mouse
  drivers check before INT 15h/C2. Now "Installed at PS/2 port" and the
  pointer moves both ways. Click on a menu not confirmed.
  Note for tests: the control port keeps the PS/2 pointer position per
  connection, so drive relative moves over ONE connection; and moves within
  one 10 ms flush are summed.
- FIXED (this push) mode 13h drew a grey ramp: dac_init() set only the 16
  EGA colours; now the VGA BIOS's standard 256-colour default palette.
- OPEN Alt/Ctrl combinations (see Open).
- Note: FreeDOS's installer prompt drops the first key after boot and wants
  N then Enter; not a vslop issue as far as seen.

## 2026-12-17 10:05 - b63f422 (vslop.exe ff865a52) - PASS
Linux direct kernel boot on WHP, first run on Windows: Alpine 6.6.134-virt
(`build/test-vmlinuz`, `build/test-initrd.gz` from tests/test_linux_boot.sh)
through the instance manager, `-kernel vmlinuz -initrd initrd.gz -smp 2 -m 512
-serial tcp:auto`: shell in 0.4 s, ACPI + I/O APIC, "Brought up 1 node, 2
CPUs", timer and ttyS0 interrupts through the IO-APIC, typed commands
answered over the serial TCP port, no PMU. Again with `-noapic`: PIC (8259)
only, 1 CPU, shell answers, `poweroff -f` halts. Stage L marked done.

## 2026-12-17 09:00 - 4fb29e3, ac3028d - PARTIAL
Ubuntu 22.04 guest on WHP with -nested (KVM inside vslop): make test bootdemo PASS; test_linux_boot PASS (APIC+2 CPUs and PIC only; hung before the PMU fix in cpu_pmu.h); test_ahci PASS; test_net PASS; test_virtiofs_linux PASS (first run with Linux's real virtiofs driver).
- test_usb (OVMF part) FAIL: Ubuntu 22.04's OVMF (edk2 2022.02) goes to the EFI shell and never prints "Press any key"; the test assumes a newer OVMF. Test issue, OPEN.
- test_iso_boot FAIL: Alpine 3.20.8 reaches "localhost login:" on ttyS0, but its DRM driver switches the std VGA (1234:1111) to a 1024x768 framebuffer, so the keys typed on tty1 and -expect on the text screen never meet. Adding "nomodeset" at the ISOLINUX boot: prompt did not change it. Test issue (since the std VGA was added), OPEN.
- CI "Linux tests" had failed since 2026-12-16 03:57: tests/test_tpm.c lacked guest_mem.h (gpa_fixed implicit; error on CI's gcc). Fixed in ac3028d.
Windows 11 Home on WHP (2026-12-17): -smp 2 now gives 2 processors (cpu_topo.h); NAT zero-window stall fixed (2c6b50b), ten 1 GB downloads 1.3-1.9 Gbit/s.
