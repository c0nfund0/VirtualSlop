# VirtualSlop security review

This file is the result of a security review of vslop's own code. It is a
list of findings, not a disclosure policy. SEC-001, SEC-002 and SEC-003 were
fixed on 2026-12-16, before this file was published; SEC-004, SEC-005,
SEC-007, SEC-008 and SEC-012 were fixed next, and SEC-009 partially (see
each finding's **Status** line for what is and is not covered); the rest are
**open**. A second, independent review found four more issues (NEW-1 to
NEW-4, section "Second review"); all four are addressed. A third review
(2026-12-18, section "Third review") covered the code added on 2026-12-17
and the host-side tools, and worked down the open findings: SEC-010 is
fixed, SEC-006 and SEC-009 further narrowed. The 0.2.0 audit (2026-12-19, section
"The 0.2.0 audit", report in docs/audit/0.2.0/) found 25 more; all are fixed
for 0.2.1 except AUD-06 (release signing), listed under "Open items". Whether to fix them in C or to move to Rust is a later decision;
the section "Patterns" collects what bears on it. The threat model for vslop
as it is now is the next section; SEC-015 and SEC-016 are fixed for 0.7.0,
SEC-017 is a known limit.

## Threat model (0.7.0, 2026-12-31)

What is protected, who attacks it, where each trust boundary runs in the
code, and what is out of scope. It replaces the short model of the first
review (next section, kept as that review's record); that section's
severity scheme still applies. The sections further down give the detail;
this one is the map.

### What is protected

1. **The host user's account**: every file the user can read or write,
   their programs and credentials. vslop runs as that user (with
   `-service`, as a virtual service account; with the GPU partition of
   `-engine hcs`, or while the user is not in "Hyper-V Administrators",
   elevated). Whoever controls the vslop process has what it can reach
   after the sandbox ("The process sandbox"; the HCS engine has none,
   SEC-017).
2. **The host itself**: memory outside guest RAM (a write there is a VM
   escape), its disks (filling one), CPU and handles (budgets), its
   loopback services and LAN (SEC-011).
3. **Other VMs**: their disks, snapshots, internal networks, control
   ports.
4. **The guest's own data against other local users**: its disks, memory
   (snapshot and state files), its traffic on an internal network, its
   clipboard and transfers.
5. **Secrets vslop holds**: control-port tokens, VNC passwords,
   internal-network keys, the TPM state (what a guest sealed: BitLocker,
   LUKS), UEFI variables, the module signing key of an HCS VM.

### Attackers

| Attacker | Controls | Typical goal |
|---|---|---|
| **The guest** (primary) | every register, port and MMIO write, every byte of guest RAM a device reads, from several vCPUs at once; the timing; everything it sends on a network card, the agent's port, the TPM, the serial line; with `-engine hcs`, everything it sends on its Hyper-V sockets | take over the vslop process, crash or hang it, reach host services or files, starve the host |
| **Files the user opens** | disk images (raw, VDI, VHD, VHDX and their parent locators, ISO), appliances (OVA/OVF, VMDK), `.vbox` files, a guest state file (`.vmgs`), snapshots.cfg, `linked-clones.cfg`, machine snapshot and state files, a hosts file for `dns-hosts=`, firmware images; the links in a VM folder | memory corruption in a parser, a path out of the VM folder, huge allocations |
| **Network peers** | control-port clients without the token, serial (`-serial tcp:`), VNC and gdb clients, USB/IP servers, whatever answers the NAT, the LAN behind a bridged card, local processes sending datagrams to an internal network's 127.0.0.1 ports | log in without the token, crash vslop, inject frames |
| **Other local users** | files in shared places, squatted ports and pipe names | read keys or captures, take a listener's place, plant a file vslop then trusts |
| **Local programs with less rights than an elevated vslop** (`-engine hcs`) | drops on its window, the VM folder's files | use the elevated process to reach what they cannot |
| **Downloads** | the guest tools disc's packages, the sources of libtpms, OpenSSL and EDK2, the CI's actions | a substituted package |
| **The update server** or anything in its place | the JSON answer | text shown to the user, a link opened |

Trusted: the owner - the command line, the paths the owner types,
vslop-manager's dialogs, and a vm.cfg the owner starts: its disk lines,
shares, and the TPM, UEFI variable, guest state, agent, snapshot and
capture folder paths may name any place, so starting someone else's
vm.cfg is trusting it (AUD-03's residual). The single files it names for
vslop to write or read (`capture=`, `dns-log=`, `dns-hosts=`,
`audio = wav:`) are confined to the VM's folder all the same (SEC-014,
SEC-015). Also trusted: programs running as the same user (they can read
the VM's disks and keys already), administrators, the hypervisor
(WHP, KVM, Hyper-V and its VM worker) and the OS kernel.

### Trust boundaries, component by component

"Fuzz" names the targets in `tests/fuzz/`.

| Component | Code | Who attacks it | What limits it |
|---|---|---|---|
| Guest memory | `src/core/guest_mem.*` | guest | the only code that turns a guest address into a pointer; ranges checked; `tests/test_guest_mem.sh` refuses others |
| Legacy devices (PIC, PIT, CMOS, i8042, UART, VGA, PCI configuration, PM, I/O APIC) | `src/dev/` | guest | register-level state machines; fuzz `legacy` |
| Built-in BIOS | `src/bios/` | guest, disk images | checked addresses (SEC-001), the trap only in the BIOS's own mode (AUD-22); fuzz `bios` |
| IDE, AHCI, NVMe | `dev_ata.c`, `dev_ahci.c`, `dev_nvme.c` | guest | descriptors read once (SEC-005), transfer sizes bounded, work per pass bounded; fuzz `ide`, `ide2`, `ahci`, `race_ahci`, `nvme` |
| fw_cfg, ACPI, SMBIOS, UEFI flash | `dev_fwcfg.c`, `dev_acpi.c`, `dev_smbios.c`, `dev_pflash.c` | guest | SEC-002; fuzz `fwcfg`, `pflash` |
| e1000e | `dev_e1000e.c` | guest | segmentation checks (NEW-3), work per doorbell (`E1K_TX_WORK_MAX`); fuzz `e1000e` |
| virtio (net, blk, gpu, fs, serial, input, rng) | `dev_virtio*.c` | guest | one ring walker (`virtq_pop()`), budgets per doorbell; fuzz `virtio_net`, `virtio_blk`, `virtio_gpu`, `virtiofs`, `agent`, `virtio_input`, `virtio_rng` |
| 3D (`-gpu3d`, off by default) | `src/host/host_gpu3d.c`, virglrenderer | guest | "3D GPU": the widest surface toward third-party code and the host's GPU driver; `-profile secure` refuses it |
| Shared folders | `dev_virtiofs.c`, `src/host/host_fs_*.c` | guest | one checked name at a time under the share's root, no links followed |
| xHCI, USB HID, USB/IP | `dev_xhci.c`, `usb_hid.c`, `usb_pass.c`, `src/net/usbip.c` | guest; the USB/IP server | ring bounds (SEC-004), replies copied under the lock (AUD-01, AUD-17); fuzz `xhci`, `usbip` |
| TPM 2.0 (native engine) | `dev_tpm.c`, `tpm_file.c` | guest; the state file | command sizes, libtpms off the device lock; fuzz `tpm` |
| HD Audio | `dev_hda.c` | guest | buffer positions and lists bounded; fuzz `hda` |
| VM exits | `src/vslop.c`, `src/vslop_kvm.c`, `src/core/mmio_insn.c` | guest | access sizes checked (NEW-1, NEW-2), a crashed state instead of an exit (SEC-009); the instruction decoder has fuzz `mmio_insn`, the handlers were read only |
| NAT, DNS control, query log | `net_user.c`, `net_nohost.c`, `net_ip6.c`, `net_dns*.c` | guest; the internet, the LAN, the resolver; a hosts file | host closed by default (SEC-011), `restrict=`, budgets; log lines escaped; fuzz `net`, `dns`, `dnshosts`, `dnsctl` |
| Bridged card | `net_bridge.c` | guest; the LAN | frame sizes bounded both ways; by design the guest is a machine on the LAN, with no NAT and none of `restrict=`'s rules |
| Packet capture | `net_pcap.c` | guest (contents, pace) | file cap, bounded queue, a file private to the user |
| Internal networks | `net_inet.c`, `net_inet_proto.c`, `net_seal.c` | guests on the network; local processes | every datagram authenticated and checked for replay, 16 members; fuzz `inet`, `inetsw` |
| Control port, pipes | `src/ctl/control.c` | peers without the token | loopback by default, a token off loopback, rate limit (AUD-11); pipes: local only, for the user, SYSTEM and Administrators; fuzz `control` |
| Serial over TCP, VNC, gdb | `serial_tcp.c`, `vnc.c`, `gdbstub.c` | network peers | the same listener rules (AUD-09, AUD-10); fuzz `vnc`, `gdb` |
| Guest agent (virtio-serial, or Hyper-V socket 50126) | `src/ctl/agent*.c`, `src/host/agent_hvsock_win.c` | guest | strict parsers, transfers confined to the agent folder, names cleaned; the same code behind both channels; the socket is bound to the one VM; fuzz `agent` |
| Fast view (Hyper-V socket 50125) | `src/core/fastview.c`, `src/host/hcs_fast_win.c` | HCS guest | every message checked before use, rectangles inside the frame; a refusal ends the connection; fuzz `fastview` |
| Sound and microphone (Hyper-V socket 50128) | `src/core/fastaudio.c`, `src/host/hcs_audio_win.c` | HCS guest (Windows) | every message checked before its body is read, a fixed buffer; the microphone only with the owner's switch on; fuzz `fastaudio` |
| Module signing service (Hyper-V socket 50127) | `src/ctl/sign_svc.c`, `src/host/sign_hvsock_win.c` | HCS guest (Linux with Secure Boot) | two request forms of at most 64 bytes; signs any digest that guest sends, with a key only that VM trusts; `tests/test_sign_svc.sh` |
| HCS engine | `src/host/hcs_win.c`, `hcn_win.c`, `hcs_view_win.c`, `src/core/hcs_doc.c` | guest, through the services above and the console (Windows' own RDP control, fed by Hyper-V's VM worker); vm.cfg | the devices are Hyper-V's, not vslop's; an elevated vslop removes its privileges before those services take data, but stays an administrator at High integrity; a network restriction HCS cannot keep means no network ("The HCS engine") |
| GPU partition (`-gpu partition`) | `src/host/hcs_win.c` (asks for it) | HCS guest | nothing in vslop: the guest's GPU calls go to the host's GPU driver and kernel through Hyper-V. It needs elevation and widens what a guest can attack; do not use it for untrusted guests |
| Guest state file (UEFI variables, vTPM) | `src/disk/vmgs.c`, `src/host/vmgs_seal_win.c` | the file; the guest that wrote it; other local users | bounds, CRCs, strict JSON, written only while the VM is off; private to the user or sealed; fuzz `vmgs` |
| Disk images and chains | `disk_vdi.c`, `disk_vbox.c`, `disk_vhd.c`, `disk_vhdx.c`, `disk_chain.c` | files the user opens | tables checked before the guest's first request (SEC-012); a parent only inside the VM folder or named by vm.cfg; fuzz `vdi`, `vhd`, `vhdx` |
| Appliance import | `ova.c`, `ovf.c`, `xml_lite.c`, `img_read.c`, `inflate.c` | files the user opens | plain member names, digests checked when there is a manifest, sizes bounded, built in a temporary folder; fuzz `ova`, `ovf`, `img`, `inflate` |
| Disk snapshots, linked clones, save state | `disk_snap.c`, `disk_snap_ops.c`, `linked_clones.h` | files the user opens | `dsnap_path_inside()` (links resolved, also for a file not made yet), strict names; fuzz `snaptree`, `links` |
| Machine snapshots | `src/core/snap_fmt.c`, `vslop_snap*.c` | files the user opens | the whole file checked before anything applies; fuzz `snapshot` |
| VM file, library | `src/core/vslop_config.c`, `src/ctl/vmlib.c`, `src/manager_core.h` | files the user opens | 64 KB, limits on lines and values, single files confined to the folder (SEC-014, SEC-015); fuzz `config` |
| vslop-manager | `src/manager_*.h`, `manager_win.c` | files, usbipd's output, the listener it talks to | the same parsers, the listener's process checked before the token is sent (AUD-16); a normal process, it asks for elevation per start; fuzz `usbipd` |
| Update check | `src/manager_update*.h` | the update server | off until asked, one host, 2 MB, strict JSON, nothing downloaded or run; fuzz `update` |
| Guest tools disc | `tools/make_guest_tools.py`, `tools/guest-tools.lock` | downloads | SHA-256 pinned per file; signatures checked before a driver is installed |
| Process sandbox | `sandbox_posix.c`, `sandbox_win.c` | an escaped guest | Linux: Landlock and seccomp; Windows: job object, mitigations, privileges, no integrity change (SEC-017); not applied with `-engine hcs` |

### Out of scope

- Bugs in the hypervisor, the host kernel, the GPU driver and the CPU
  (side channels between the guest and other processes included).
- Third-party code's own bugs (libtpms, OpenSSL, OVMF, SDL, virglrenderer,
  Windows' RDP control, the guest's drivers); vslop pins and updates what
  it ships.
- A program running as the same user, an administrator, physical access.
- Denial of service by the owner's own settings.
- What a guest does to itself; guests on one internal network, or a
  bridged guest and the LAN, attack each other as machines on a LAN do.
- Hiding the guest's memory or its vTPM from the host's owner.

## Scope, threat model and method of the first review (2026-12-16)

**Code:** commit `0840c70` (branch `bootstrap`), everything under `src/`:
`vslop_core.h` (bus, legacy devices, built-in BIOS, Linux loader), the
device modules `dev_*.h`, `usb_hid.h`, `net_user.h`, `disk_vdi.h`, and the
two platform layers `vslop_kvm.c` (Linux/KVM) and `vslop.c` (Windows/WHP).
`bios_fast.S` and the guest-side BIOS bytes were not reviewed as host code
(they run inside the guest). Third-party code (libtpms, OpenSSL, OVMF) is
out of scope.

**Threat model.** The guest is the attacker: its kernel can program every
emulated device with any value at any time, from several vCPUs at once, and
owns every byte of guest RAM that devices read as DMA structures. This is the
"Stage S" goal in docs/ROADMAP.md (running untrusted software, malware
analysis). Severity is judged for that use:

| Severity | Meaning here |
|---|---|
| Critical | The guest can write or read host memory outside guest RAM in a normal configuration: a VM escape primitive. |
| High | The same, but needing an unusual configuration or a hard race; or a reliable leak of host memory. |
| Medium | The guest can crash or hang the vslop process (host-side denial of service), or get at host resources it should not reach. |
| Low | Bugs with a small or theoretical effect: undefined behaviour without memory damage, slowdowns, trouble from untrusted image files. |
| Info | Hardening notes and design choices worth knowing. |

Secondary inputs, ranked lower: untrusted disk images given to `-hda` /
`-cdrom` / `-fda` (raw, ISO, `.vdi`), data arriving from the network into the
user-mode NAT, the TPM state file, and the command line (trusted).

**Method.**
1. Reading all of `src/` (about 10,400 lines), with every guest-reachable
   entry point (port and MMIO handlers, DMA engines, BIOS calls, VM-exit
   handlers) followed to the memory it touches.
2. Fuzzing the device models with libFuzzer + AddressSanitizer +
   UndefinedBehaviorSanitizer (harness in `tests/fuzz/`, section "Fuzzing").
3. A reproducer input for every memory-safety finding from step 1, run under
   the same sanitizers (`tests/fuzz/repro/`).
4. Static analysis: `gcc -fanalyzer` (GCC 11.4) and `clang --analyze`
   (clang 14) on `src/vslop_kvm.c` (which includes the whole core).

"Confirmed by running" below means a sanitizer report from the actual
vslop code (compiled into the harness with a stub platform layer); "by
reading only" means no run reproduced it. Nothing was run against a real
hypervisor; on WHP and KVM the bugs land in the real process the same way,
since the core is the same code.

**Effort.** Fuzzing: 11 targets, about 4.5 CPU-hours in total (15-30 minutes
per target; details in "Fuzzing"). Tools: clang 14 libFuzzer with
AddressSanitizer and UndefinedBehaviorSanitizer, GCC 11.4 `-fanalyzer`,
clang 14 static analyser. No product code was changed; the review added only
`tests/fuzz/`, a `make fuzz` target and this file.

## Summary

| ID | Severity | Component (file) | Title | Found by | Status |
|---|---|---|---|---|---|
| SEC-001 | Critical | BIOS INT 13h (`vslop_core.h`) | Extended disk read/write: 64-bit buffer address wraps the RAM check; host memory read and write | review; confirmed by reproducer | fixed |
| SEC-002 | Critical | fw_cfg DMA (`dev_fwcfg.h`) | DMA address wraps the RAM check; host memory write | review; confirmed by reproducer; also found by the fuzzer | fixed |
| SEC-003 | Medium | IDE (`dev_ata.h`) | NULL dereference when an empty device is selected mid-command | review; confirmed; also found by the fuzzer | fixed |
| SEC-004 | Medium | xHCI (`dev_xhci.h`) | Endless loop on an OUT endpoint ring that links to itself | review; confirmed by reproducer | fixed |
| SEC-005 | Medium | AHCI (`dev_ahci.h`) | PRD table fetched twice from guest memory, unbounded second pass: OOB read past guest RAM | review; confirmed by two-thread reproducer | fixed |
| SEC-006 | Low | BIOS, fw_cfg, TPM, e1000e | Device lock held across long or guest-chosen waits | review | fixed (2026-12-18: INT 15h AH=86h, fw_cfg DMA, TSO MSS; 2026-12-19: TPM commands and large AHCI commands off the lock, e1000e transmit work per doorbell bounded) |
| SEC-007 | Low | IDE bus master (`dev_ata.h`) | Shift by 32+ bits (undefined behaviour) | review; fuzzer (UBSan) | fixed |
| SEC-008 | Low | disk I/O (`vslop_core.h`) | `lba + cnt` range check can wrap | review | fixed |
| SEC-009 | Low | platform layers | Guest-triggerable process exit (`die()`) | review | fixed (2026-12-19, WP-G): triple fault resets; refused MSIs dropped; everything else during the run stops the machine as "crashed" instead of ending vslop |
| SEC-010 | Low | consoles | Guest output reaches the host terminal unfiltered | review | fixed (2026-12-18, `src/core/term_filter.c`) |
| SEC-011 | Medium | NAT (`net_user.h`) | Guest reaches the host's loopback-only services through 10.0.2.2 | review | fixed (2026-12-18): no host access by default; `-net user,host` opts in; `restrict=internet` also blocks the LAN |
| SEC-012 | Low | VDI parser (`disk_vdi.h`) | Header values drive huge allocations; 32-bit size wrap | review; fuzzer (out-of-memory) | fixed |
| SEC-013 | Info | various | Hardening notes (emu_memory check, TPM state file writes, unchecked malloc, unlocked GUI reads) | review; gcc -fanalyzer | fixed (emu_memory, malloc; for 0.3 the TPM state file, written at most once a second); the GUI reads stay a note: a data race with no memory hazard |
| SEC-014 | Medium | VM file (`vslop_config.c`) | `audio = wav:FILE` in a vm.cfg could name any file the user can write, outside the VM folder; vslop empties and overwrites it at start | review (2026-12-20, with the 0.4 capture= work) | fixed (2026-12-20): FILE must be inside the VM's folder (`cfg_path_inside()`), else the file is refused; the same rule for `net = ...,capture=FILE` |
| SEC-015 | Low | VM file (`vslop_config.c`, `src/host/`) | The single files a vm.cfg names were confined to its folder by their text only; a link in the folder led out of it | review (2026-12-20) | fixed for 0.7.0 (2026-12-31): the folder is resolved and the file opened from that folder's handle |
| SEC-016 | Info | power button (`dev_pm.c`) | A delayed power-button press could happen twice | review (2026-12-20) | fixed for 0.7.0 (2026-12-31): the press is claimed with one atomic exchange |
| SEC-017 | Info | Windows process (`sandbox_win.c`, `hcs_win.c`) | vslop.exe keeps the user's integrity level (High when elevated), and the HCS engine applies no sandbox | review (2026-12-20, 2026-12-31) | known limit |

Count: 2 Critical, 0 High, 4 Medium, 6 Low, 1 Info. Fixed so far (13 of 13):
SEC-001, SEC-002, SEC-003, SEC-004, SEC-005, SEC-006 (2026-12-19: the last
part, the e1000e's transmit doorbell), SEC-007, SEC-008, SEC-009
(2026-12-19, WP-G: a "crashed" state instead of an exit), SEC-010,
SEC-011 (2026-12-18: the host is closed by default, `-net user,host` opens
it), SEC-012, SEC-013 (for 0.3: the TPM state file's writes; its GUI-read
note is a data race without a memory hazard and stays a note).
SEC-014 (2026-12-20, after that count): a VM file's `audio = wav:FILE`
was a path found in a file (security rules 1 and 4) used as a write
target with no containment: a VM folder from someone else could make
vslop empty any file of the user's. Now a vm.cfg names such files only
inside its folder (relative, no drive or `:`, no `..`), checked by
`cfg_path_inside()` with `dsnap_path_inside()`'s text rule, and the line
is refused otherwise; `-audio wav:FILE` on the command line is the
user's own path and unchanged. vslop-manager's command-line import
writes the file's name only (into the VM's folder) and says so. Test:
`tests/test_config.c` (absolute, `..`, backslash `..`, drive and UNC
paths refused; failed before the fix).

**SEC-015** (fixed 2026-12-31). SEC-014's rule read the text of `capture=`,
`dns-log=`, `dns-hosts=` and `audio = wav:`; the file's opener refused a
link as the last part but followed one in a folder before it. Low, because
the same vm.cfg may name any disk. Now `host_capture_create()` and
`host_confined_read()` open the VM's folder, then the file's folder, check
by handle that the second is inside the first, and open the file relative
to the handle just checked, so the check and the open are one resolution
(Linux: `openat()`; Windows: `NtCreateFile()` with a root
handle, the folders compared by their final names). A VM folder itself
reached through a link works as before. The same fault in what vslop finds
by itself: a `Snapshots` folder that is a link out of the VM's folder is
refused before a snapshot is written or a saved state resumed through it,
and vslop-manager's temporary files and an elevated vslop's console.log
are not written through a link. Tests: `tests/test_vmfolder_links.sh`,
`tests/test_disk_snap.sh`; the Windows side ran under Wine only, not yet
with real junctions, network drives or paths over MAX_PATH.

**SEC-016** (fixed 2026-12-31). The watcher thread and the guest agent's
"the shutdown failed" reply both tested and then cleared the deadline of a
delayed press, so both could press. The deadline is now taken with an
atomic exchange, and the forced switch-off's likewise. Test:
`tests/test_pm_button.sh` (with ThreadSanitizer).

**SEC-017** (known limit). On Windows the sandbox limits what an escaped
guest can start, load and inject, not which of the user's files it can
open: vslop.exe keeps the integrity level it was started with. Whether WHP
works at low integrity or in an AppContainer is not documented and has not
been tried. The HCS engine applies neither the job object nor the
mitigations; it removes its privileges when elevated, and nothing when
not. An unelevated process for everything guest-facing is planned after
0.7.0 (docs/HCS_ENGINE.md).

## Second review (2026-12-16)

An independent second pass (another agent, same threat model, gcc ASan/UBSan
harnesses, pattern scans; not run on a hypervisor) re-verified SEC-001 to
SEC-003 as fixed and reported four new items. Fixes and assessment:

| ID | Severity (theirs) | Where | Issue | Status |
|---|---|---|---|---|
| NEW-1 | High | `vslop_kvm.c` port I/O exits | `uint32_t v` filled with `memcpy(&v, data, io.size)`: an 8-byte size would overflow it | hardened; see below |
| NEW-2 | Low | `vslop.c` `handle_io`, `emu_io` | 8-byte access: shift by 64 (UB), RAX truncated | hardened |
| NEW-3 | Low | `dev_e1000e.h` TSO | checksum seed read at guest-chosen `tucso`, not checked against the packet | fixed |
| NEW-4 | Info | `dev_vga.h` `vga_place_fb` | `at + VGA_FB_SIZE` wraps for a BAR near 2^64 | fixed |
| (SEC-013) | Info | `vslop.c` `emu_memory` | `g + n <= ram_size` wraps (bounded by WHP's GPA limit) | fixed |

- **NEW-1 / NEW-2, assessment:** the review's trigger (`out dx, rax` /
  `in rax, dx`) does not exist on x86: IN and OUT take only AL, AX or EAX,
  and REX.W is ignored for them, so KVM and WHP report sizes of 1, 2 or 4
  only. Neither finding is reachable from a guest as far as we know, so the
  High rating does not apply. The code still trusted the size field, though,
  and checking costs nothing: the KVM exits now ignore any size other than
  1, 2 or 4, and the WHP handlers treat one as 4.
- **NEW-3:** the TSO path now requires `tucso + 2 <= hdrlen` (the checksum
  field lies in the headers) and otherwise sends the packet unsegmented, as
  for other malformed contexts. It never left the static packet buffer, so
  this was a correctness fix more than a memory-safety one.
- **NEW-4:** a framebuffer BAR within 16 MB of 2^64 is now refused before
  the end address is computed.
- **`emu_memory`:** the last hand-written `a + n <= limit` check found in the
  tree, now in the overflow-safe form, for both low and high RAM.
- **Re-checked after these changes:** `make test`; all 9 reproducers clean;
  `race_ahci` clean; 90 s fuzz runs of `ahci`, `e1000e`, `net`, `xhci` and
  `legacy`, and 60 s of `ide` and `vdi`, with nothing found. NEW-1/2 are in
  the platform layers, which the harness does not cover; they were checked
  by reading and by compiling both builds.

## Third review (2026-12-18)

Same threat model (a hostile guest; for the host-side tools also a hostile
file or network peer: a download, a guest's serial output). Scope: what was
added on 2026-12-17 - the virtio GPU and the `dev_virtio.h` changes it
needed, SMBIOS, the TPM's PPI area and `etc/tpm/config`, the virtio-fs mode
bits on Windows hosts, the WHP dirty-page display path, the "drop a refused
MSI" change, `-guest-tools`, the AltGr key handling - and the host-side
tools `tools/vslop_serial.py`, `tools/make_guest_tools.py`,
`tools/guest-tools/windows/install.ps1`, the new `tools/vslop_mgr.py`
options and the `-config` keys. Method: reading, unit tests for each fix,
10-minute fuzz runs (table below); no hypervisor was needed for any fix
except where noted. Then the oldest open findings (SEC-006, -009, -010,
-013).

| ID | Severity | Where | Issue | Status |
|---|---|---|---|---|
| R3-1 | Low | `tools/vslop_serial.py` | The guest's output (`run:` results, the last output after a failure) was printed to the user's terminal with escape sequences intact: a guest could set the title, write the clipboard (OSC 52) or fake text | fixed |
| R3-2 | Low | `tools/vslop_serial.py` | `sac-login:USER:PASSWORD`: a password given on the command line is in every user's process list; an echo of it would have gone to `--log`, stdout and stderr | fixed (warning; redaction) |
| R3-3 | Low | `tools/guest-tools/windows/install.ps1` | WinFsp's MSI and `virtiofs.exe` were checked where they lay and then used from there: run from a copy of the disc in a folder other users can write to, a file could be swapped between check and use (an elevated install of anything) | fixed; not run on Windows |
| R3-4 | Info | `tools/make_guest_tools.py` | `--from DIR`: a file was hashed, then copied (could change in between); the lock file's URL picked the file name under `build/` unchecked | fixed |
| R3-5 | Info | `src/core/vslop_config.c` | A relative path value starting with `-` (config file in the working folder) reached `main()` as an option word: `guest-tools = -m` became `-guest-tools -m` (FILE is optional there) | fixed |
| R3-6 | Low | `src/vslop_kvm.c` `hv_msi()`, `hv_msi_pin()` | Every refused MSI printed a line (a guest could grow the host's log file without bound); a route KVM refused for a guest-programmed I/O APIC entry ended vslop | fixed |
| R3-7 | Info | `src/host/host_fs_win.c` | On Windows hosts every share entry shows as root's with 0777 / 0666 (commit 7ffe6fe), so inside the guest any user may change or delete any file of a writable share | fixed (2026-12-19: one owner - the mounting user or `,uid=`/`,gid=` - folders 0755, files 0644 / 0444 read-only; `,ro` no write bits) |
| R3-8 | Info | `src/dev/dev_virtio_gpu.c`, displays | The scanout size is the guest's (each side up to 16384, the resource within the 256 MB budget); the window, `-screenshot` and the control port's `screen` allocate a picture of that size (another 256 MB, plus the PNG) | fixed (2026-12-19): the displays get at most the top-left 8192x8192 |
| R3-9 | Low | `src/ctl/serial_tcp.c` with the guest tools' `serial-console.ps1` | `-serial tcp:` has no token (by design, for kd and plain consoles). Since 2026-12-17 the guest tools and README turn on Windows' SAC on COM1, and SAC answers `restart`, `shutdown`, `crashdump`, process lists and kills, and network settings without a login: any process on the host - and any vslop guest with `-net user,host` (plain `-net user` before 2026-12-18), through 10.0.2.2 - that reaches the port controls the guest that way, and can try passwords at its login prompt | fixed (2026-12-19: optional `,token=`, `-serial pipe:`; the manager forces a token) |

- **R3-1:** `printable()` removes every C0 and C1 control but newline and
  tab (and DEL) from what the tool prints of the guest's output; `--log`
  stays raw by design and says so. Test: case 8d of
  `tests/test_serial_wait.py` (RIS, OSC 52, an 8-bit CSI and BEL in a
  command's output; nothing but text reaches stdout/stderr).
- **R3-2:** a literal password now gets a warning before connecting (the
  docs and README point to `sac-login:USER:env` with `$VSLOP_SAC_PASSWORD`).
  The password (3 characters or more) is replaced by `****` in the matched
  text and in `--log`; a password split between two reads is caught by
  holding back a log tail that could start one. SAC does not echo the
  password, so this guards against a guest that does. Same test case (the
  echo is split over two sends).
- **R3-3:** both files are first copied into `%ProgramFiles%\vslop-tools`
  (writable by Administrators only), the copy is checked, and only the
  copy is used (`virtiofs.exe` is moved into place only after its check;
  the MSI copy is removed after the install). Driver packages are not
  copied: `pnputil` checks each file against the catalog itself, so a swap
  there fails Windows' own check. The signature checks match the signer by
  a subject wildcard (`*Navimatics*`, `*Red Hat*`, Microsoft's hardware
  publisher) on a chain Windows trusts; pinning certificates was not done
  (it breaks on renewal), and the downloads are already pinned by SHA-256
  when the disc is built. **Not run:** there is no PowerShell here; it
  needs a run in a Windows guest (disc rebuilt with
  `tools/make_guest_tools.py`, then `install.cmd` as Administrator).
- **R3-4:** `--from` copies first and hashes the copy; the lock file's file
  names must be plain names (letters, digits, `._+-`, no `..`). The ISO
  extraction itself was re-read and is sound: hash before any read,
  `bsdtar` without `-P` (no absolute paths, no `..`, no writing through
  links), and `check_tree()` refuses any link or special file afterwards.
  Note for runs on this machine: `--from` puts a 700 MB copy of the
  virtio-win ISO under `build/guest-tools/dl`.
- **R3-5:** `cfg_resolve()` puts `./` in front of such a path. No security
  effect (a config can only give options the command line has), but the
  option meant was silently a different one. Tests in `tests/test_config.c`.
- **R3-6:** the same "drop and show the first 8" as `hv_msi()` on WHP
  (2026-12-17); a refused route is forgotten and its interrupt dropped. Not
  run against a KVM that refuses one (no way to make this kernel refuse);
  compiled and covered by the Linux boot tests' ordinary path.
- **R3-7 (fixed 2026-12-19):** a Windows host has no Unix owners, so
  `host_fs_win.c` now gives folders 0755 and files 0644 (0444 with the
  read-only attribute, no execute bits), and `dev_virtiofs.c`
  (`hfs_host_owners` = 0) shows every entry as owned by one guest user:
  `,uid=N`/`,gid=N` if given, else the uid/gid of the FUSE_INIT request
  (the user that mounted the share, usually root; virtiofsd's default is
  to pass owners through, which a Windows host cannot). A `,ro` share
  shows no write bits. `chmod` maps the owner's write bit to the
  read-only attribute and ignores the rest (as before); `chown` is
  refused except to the owner already shown (a no-op, for `cp -p`).
  Inside the guest, other users now get read-only access through the
  guest kernel's own permission check; the host-side boundary (the
  share's root, `,ro`, the escape checks) is unchanged. A user who wants
  to write as non-root gives the share `,uid=` (docs/USAGE.md "Shared
  folders"). Tests: `tests/test_virtiofs.sh` (`test_owners()` forces a
  host without owners on Linux too; `VIRTIOFS_WINE=1` checks the Windows
  modes, chmod and chown). Linux hosts are unchanged.
- **R3-8:** bounded (not a crash or an unbounded allocation), so left open
  at first. Fixed 2026-12-19: `DISPLAY_MAX_W`/`_H` (dev_display.h, 8192
  each) cap what `display_size()` reports for a scanout; a larger one is
  shown clipped to its top-left part (the guest pointer still maps over
  the whole scanout). `tests/test_virtio_gpu.c`: 16384x16 and 16x16384
  scanouts render as 8192x16 / 16x8192, pixel for pixel, under ASan.
- **R3-9:** not fixed here: a token on the serial line would change its
  contract for every client (kd bridges, `vslop_serial.py`, the manager's
  `serial`), so it needs a design decision. Fix direction: an optional
  `-serial tcp:PORT,token=SECRET` whose client sends the token as its first
  line (the manager would make one per instance and hand it to its
  clients, as for `-control`). Until then: test instances run with
  `-net user,nohost` (they cannot reach any host port), the stable instance
  is trusted, and SAC on a guest whose host has other, untrusted local
  users should stay off.
  **Status (2026-12-19, WP-F):** fixed as that direction says:
  `-serial tcp:PORT,token=SECRET` (first line, constant-time compare,
  10 s, nothing sent back, a wrong one closes; bytes after the line go to
  the guest; until then the client does not count as connected) and
  `-serial pipe:NAME` (owner-only pipe, as `-control pipe:`; WinDbg/kd
  open it directly). `vslop_mgr.py` gives every instance's `-serial tcp:`
  a random token when the uploaded build knows the option (it looks for
  the option's message in the file; older builds would refuse it and get
  none), `token NAME` hands it out, and `vslop_serial.py mgr:NAME` sends
  it. Without `,token=`, `-serial tcp:` is as before. See "Control-plane
  transports".
- **Read and found sound:** every virtio GPU command (lengths, resource ids,
  the 64-bit rectangle and transfer checks, backing re-checked at each copy,
  the cursor copy, unref of the shown resource, reset), the `dev_virtio.h`
  changes (`bar`, `devcfg_write` bounded by `devcfg_len`, notify index by
  `nq`); SMBIOS (built from vslop's configuration only, a bounded writer);
  the PPI area (any access size stays inside its 400h bytes; that it
  survives a reset and that the firmware acts on a guest's request after
  the user's confirmation is the PPI specification's design); the WHP
  dirty-page path (lock order device lock -> `hv_map_lock` everywhere, the
  bitmap's page loop bounded by the 16 MB framebuffer, the virtio GPU's
  dirty rectangle clamped); the `-guest-tools` drive (read-only, its own
  slot); the AltGr test (host input only); `tools/vslop_mgr.py`'s `-vga`,
  `-uuid` (whitelisted values) and `-guest-tools` (a read-only file through
  the same `resolve()` as `-cdrom`; always given a value, so vslop's
  optional FILE cannot take the next option); `-config`'s new keys.

**Fuzz runs (2026-12-18, clang 14 libFuzzer + ASan + UBSan, 4 cores
shared with other work).** The first five on the code as reviewed, the
last three on the code with this review's fixes (the targets whose code
changed). All earlier reproducers in `tests/fuzz/repro/` run clean on the
fixed code.

| Target | Time | Executions | Coverage (edges) | Crashes / UBSan |
|---|---|---|---|---|
| virtio_gpu | 10 min | 155,059 | 1613 | 0 / 0 |
| virtiofs | 10 min | 1,377,740 | 2991 | 0 / 0 |
| control | 10 min | 25,602 | 1063 | 0 / 0 |
| gdb | 10 min | 1,038,972 | 934 | 0 / 0 |
| vdi | 10 min | 5,849,098 | 1795 | 0 / 0 |
| fwcfg | 3 min | 90,484 | 1735 | 0 / 0 |
| e1000e | 3 min | 270,007 | 4057 | 0 / 0 |
| bios | 3 min | 97,970 | 2614 | 0 / 0 |

`control` runs slowly (42 per second: each input sets up sockets and the
machine), so its 10 minutes say less than the others'.

Also run after the fixes: `make test` (all PASS; the three TPM tests
skipped for want of libtpms/ACPICA in this checkout), and on WHP the
Windows build boots Linux (`-kernel`, 2 CPUs, `-net user`) to a shell over
`-serial tcp:` and powers off cleanly. The changed paths themselves (INT
15h AH=86h, the console filter on Windows, the KVM MSI routes) were not
driven on WHP.

**Older findings, worked on (2026-12-18):**

- **SEC-010, fixed:** `src/core/term_filter.c` decides what a guest may send to a
  terminal: text, UTF-8, tab, newline, CR, backspace, bell, CSI sequences
  (colours, cursor, erase, scroll regions, private modes) and two-character
  escapes pass; OSC, DCS, APC, PM and SOS strings (titles, OSC 52
  clipboard writes, terminal extensions) are dropped whole, as are CSI
  `... t` (window moves and title reports typed back as input), C1 controls
  written as UTF-8 or as stray bytes 80h-9Fh, other C0 controls and DEL.
  Used for COM1 on the terminal (`serial_tx()` in both builds) and for port
  E9h, which also stops after 16 MB (it goes to stderr, often the manager's
  `console.log`). Test: `tests/test_term_filter.sh` (cases plus 13 million
  checks on random input under ASan/UBSan).
- **SEC-006, partly:** INT 15h AH=86h releases the device lock and sleeps in
  10 ms steps that end on a reset or quit (it held the lock for up to 71
  minutes); a fw_cfg DMA read is one `memcpy` and one `memset` instead of a
  byte loop over up to gigabytes; a TSO context with an MSS below 64 is
  treated as malformed (sent unsegmented, as other malformed contexts)
  instead of 65,000 segments. Still open: TPM commands run under the lock;
  one TX doorbell may process 65,536 descriptors. (Later, WP-E2: the same
  floor for virtio-net's `gso_size`; the virtio GPU's render converts
  outside the lock.)
- **SEC-009, partly:** refused MSIs no longer end vslop on WHP (2026-12-17,
  `hv_msi()`) nor on KVM (R3-6). Still ending vslop: the WHP instruction
  emulator failing (string I/O, MMIO; e.g. a guest executing from a device
  region) and exit reasons vslop does not know - these need a decision
  (inject a fault? reset?) and a WHP run to test, so they were left.
- **SEC-013, partly:** `unescape()`'s `malloc()` is checked. Still open: the
  TPM state file rewritten on every NV write (fixed for 0.3, see SEC-013's
  status), the window's unlocked reads.
- **Files holding secrets on Windows (review D24, S9; 2026-12-19):** the
  `-tpm` state file is owner-only (SYSTEM, Administrators, vslop's user,
  `-attach-owner`; inheritance cut: `host_file_private()`,
  `src/host/win_acl.h`); vslop creates it empty and restricts it before
  libtpms stores anything, and `host_save_file()` gives each new copy the
  old one's own access list before writing a byte. vslop-manager makes
  each VM's folder owner-only the same way (inheritable; a service's or the
  VM's own grant on the folder is kept, anyone else's goes: R1), so vm.cfg's control
  token, the disk and console.log inherit it. Linux: 0600 as before (now
  also for a TPM file found world-readable). Compiled; under Wine 6 the
  calls succeed but Wine keeps no access lists, so the list is checked in
  memory there; **never run on Windows**.

**Not reviewed this time:** snapshots (`src/core/vslop_snap.c`, being changed by
another agent), the GDB stub beyond its fuzz run, `vslop-manager.exe`
(`src/manager_win.c`), `tools/vslop_mgr.py` beyond the new options, the
guest tools disc's `serial-console.ps1`, and third-party code (libtpms,
OVMF, the virtio-win drivers, WinFsp).

## The NAT's sender thread (2026-12-17)

Not a finding: a threat note for a change. `-net user` now sends the guest's
TCP data to the host from a thread of its own (`nu_sender_main()` in
`src/net/net_user.c`), so the vCPU no longer waits in the host's `send()` (about
30 us per 16 KB on Windows, inside the guest's TDT write). This adds the
first thread besides the vCPUs and the control port's server that touches
device state, so here is what it shares and why that is safe as far as we
can tell. The top of `net_user.h` has the same rules next to the code.

**What is shared.** Everything in `nu`, in every TCP record and in every
ring buffer is read and written only with the device lock held, by the vCPU
threads and by the sender alike. The sender takes the lock to pick a job
(`nu_job_take()`: the oldest connection on the send queue `nu.sq`, marked
`sbusy`; a copy of its socket handle and a pointer + length into its rx
ring), drops it for the one `host_sock_send()`, and takes it again to hand
the connection back (`nu_job_done()`). Without the lock it uses only those
copies. There is one sender, and it holds at most one job, so at most one
connection is ever busy.

**Invariants while a connection is busy** (each checked by a test, below):
1. Nobody writes the bytes the sender is reading. The vCPU side only
   appends to the rx ring past `head + n` and never beyond its capacity;
   only the sender drops bytes from the head. The bytes were written under
   the lock before the sender took them, so the mutex orders those writes
   before the `send()` (no C11 data race: the two sides touch disjoint
   bytes, and every other shared field is under the lock).
2. The buffer stays allocated. Growing a busy connection's rx ring copies it
   into a new buffer and parks the old one in `rx_old`, freed and taken off
   the budget at the hand-back. A second growth during the same send is not
   needed: the first goes straight to the largest size the window offers.
3. The socket is neither closed nor shut down, so its handle cannot be
   reused by another connection while `send()` uses it (a reused handle
   would send one connection's data down another). `nu_tcp_free()` of a
   busy connection (guest RST, abort, timers, `net_backend_reset()` on
   machine reset or F11) takes it off the hash table, the queues and the
   live count and marks it unused, but leaves the socket and the rx ring to
   `nu_job_done()`, which closes and frees them. `nu_pool_take()` never
   reuses a busy record. Shutdown after the guest's FIN happens only with
   the ring empty and the connection not busy (by the vCPU side, or by the
   sender as it hands back an empty ring), so the FIN reaches the host after
   all data before it.
4. The sender never touches the card, guest memory or the guest's frames.
   What it learns (send failed, socket full, window opened) goes into the
   record (`serr`, `sblocked`, `wupd`) and on an attention list `nu.aq`;
   `net_poll()` on a vCPU acts on it (RST to the guest, poll for
   writability, window update) and the sender `kick()`s the vCPU after
   dropping the lock.

**Lock order.** The sender holds nothing but the device lock, never across
`send()`, `kick()` (which takes the lock itself on Windows) or its wait. The
vCPU side sets the sender's event with the device lock held; the event's own
mutex (POSIX) is taken last and never held while waiting for the device
lock. The control port's pause and the GDB stub park the CPUs with the lock
released, so the sender keeps draining already-accepted data while the
guest is stopped; it starts nothing new.

**What a malicious guest can try, and what happens:**
- *Fill the rings / huge windows.* What the guest sends is copied into the
  rx ring only up to its capacity, which is bounded per connection (256 KB)
  and by the global budget (`NU_BUF_BUDGET`, 256 MB; the old buffer of a
  growth counts until freed). The advertised window is the ring's free
  space, so a guest that respects it never loses data; one that does not
  has the excess dropped unacknowledged. The guest's own receive window only
  affects the other direction, which did not change.
- *FIN/RST races.* A FIN while the sender is mid-send is recorded
  (`guest_fin`); no more data is accepted after it, and the host socket is
  half-closed only once the ring is empty and the connection is not busy. A
  RST (or anything else that closes the connection) while busy leaves the
  socket and buffer to the sender, as in 3. A new connection with the same
  addresses gets a new record.
- *Budget starvation.* Every guest byte now goes through an rx ring (the
  old code sent in-order data straight from the frame), so rings are held
  more often. The test found a stall at the budget: idle connections kept
  their rings because any segment, even a keepalive ACK, counted as
  activity, and a connection waiting for the host's EOF needs tx room to
  read it. Rings now go back once empty and closed that way (FIN / EOF) or
  after a second with no data through them, whatever else arrives. A guest
  can still fill the budget with data the host does not read; that slows
  its own connections, which is what the budget is for.
- *Reset storms.* Each `net_backend_reset()` closes every connection; the
  busy one, if any, waits for its `send()` to return. Since there is one
  sender with one job, at most one record and one ring wait like that at any
  time; the rest is freed at once.
- *Starving the sender of the lock.* The vCPUs take the device lock for
  every exit, so a guest that makes many exits delays the sender; that slows
  its own upload and nothing else.
- *Clock skew.* The sender stamps `t_active` on its own thread; clocks read
  on different CPUs can disagree by microseconds (measured: up to 10 us on
  this development VM's CLOCK_MONOTONIC), which made `now - t_active` wrap
  and reset idle-looking connections. Every age in `net_user.h` is now
  computed with `nu_age()`, which treats a later stamp as age 0.

**Tests.** `tests/test_net_thread.c` (`tests/test_net_thread.sh`, in `make
test` and CI): three "vCPU" threads run a guest TCP over the e1000e's rings
against the real sender thread and loopback sockets: 240 connections of up
to 1 MB, 12 at a time (fewer under the sanitizers), TSO and MSS frames, with and without window scaling,
FIN on the last data segment or after it, `net_backend_reset()` every 0.1-0.5
s, sinks that read slowly and host sockets with small send buffers (full
sockets), a 2 MB buffer budget (exhausted), and the sender sleeping inside
some `send()` calls so connections are closed, reset and grown while it
holds them. Every byte is checked in order at the host end, every
connection no reset touched must arrive whole with a clean end, no RST
without a reset, nothing may stall, and afterwards the NAT must be empty (no
record, no busy record, no buffer bytes, empty queues). Run plain, with
ASan+UBSan and with ThreadSanitizer (gcc 11), and with no sender thread
(`-nothread`). Each of these deliberate bugs made it fail: closing a busy
connection's socket and buffer at once (TSan data race; ASan
use-after-free), freeing the old buffer at a growth (ASan and TSan
use-after-free), reusing a busy record (wrong bytes / FPE), handing back
without the lock (TSan race, wrong bytes), shutting the socket down while
busy (lost data, resets). The fuzz targets: `net` now plays the sender
itself, taking a job, running other input in between and then finishing it
with an input-chosen result (all, part, socket full, error); the job's
bytes are hashed at the take and must be unchanged and readable at the
send. `e1000e` runs with no sender thread, so the inline path is fuzzed too.

**Not covered / not sure:** the Windows side (`host_win.h` event, Winsock
`send()` on one thread while another `recv()`s and `poll()`s the same
socket, `closesocket()` from the sender, `kick()` from the sender) is
compiled only, never run; Winsock documents concurrent send/recv on a socket
as supported, but it has not been exercised here. Process exit while the
sender is inside `send()` or holds the lock is not handled specially (the
process ends; no shared state is written at exit). UDP sends, ICMP and
everything host -> guest still run on the vCPU as before.
## Shared folders (virtio-fs, 2026-12-17)

`-share TAG=DIR[,ro]` (`src/dev/dev_virtio.c`, `src/dev/dev_virtiofs.c`,
`src/host/host_fs_posix.c`, `src/host/host_fs_win.c`) is the device with the most
direct reach into the host: it opens, writes and deletes host files on the
guest's request. It is off unless `-share` is given.

**Threat model.** The guest kernel is hostile and controls everything it
sends: the virtio queue set-up (sizes, addresses), the rings and descriptor
chains (from several CPUs at once), the FUSE headers, node ids, file handles,
offsets, sizes and names. Host-side, other processes may change the shared
folder at any time, including swapping a folder or file for a symbolic link
between two guest requests. What must hold: the guest cannot read, write,
create, delete, rename, change attributes of, or learn the name of anything
outside DIR; cannot change anything in a `,ro` share; cannot make vslop
crash, hang, read or write host memory outside guest RAM, or grow its memory
or open-file use without bound. Out of scope: what the guest does inside DIR
(it owns it), and the host user making DIR itself a link (the root is opened
as given, links and all).

**How it is held:**

- *No paths from the guest.* FUSE requests name a node id plus at most two
  single components. Node ids and file handles are indexes into fixed-size
  tables (65536 nodes, 4096 handles per share) with a generation number in
  the upper 32 bits, checked on every request; a stale, forged or reused id
  gets ENOENT / EBADF. FORGET counts are clamped; the root cannot be
  forgotten; BATCH_FORGET's count is bounded by its body. "." and ".." in
  LOOKUP are answered from vslop's own table (".." of the root is the root),
  never on the host. Directory depth is capped at 128.
- *Names.* 1-255 bytes, strict UTF-8 (no overlong forms, surrogates or
  values past U+10FFFF), no `/`, `\` or NUL, not `.` or `..`. Windows hosts
  also refuse control characters, `<>:"|?*` (`:` = alternate data streams,
  drive letters), trailing dots and spaces, and the reserved device names
  (CON, PRN, AUX, NUL, CONIN$, CONOUT$, COM0-9, LPT0-9, also with
  superscript digits, with any extension). Host entries whose names fail
  these rules are left out of listings.
- *Every host access is relative and link-free.* Each request walks from the
  share root's handle, opening one validated component at a time relative to
  the previous directory: POSIX `openat(O_PATH|O_DIRECTORY|O_NOFOLLOW)`;
  Windows `NtCreateFile` with `RootDirectory` = the parent handle and
  `FILE_OPEN_REPARSE_POINT`, then a reparse-point check on the opened handle.
  A symbolic link (or junction, or any reparse point) anywhere on the way
  stops the request (ENOTDIR / EACCES), whenever it appeared: there is no
  check-then-use of a path to race. Final operations use the parent's
  handle: `fstatat`/`utimensat(AT_SYMLINK_NOFOLLOW)`, `openat(O_NOFOLLOW)`,
  `unlinkat`, `renameat`, `mkdirat`; chmod through a descriptor of the
  entry itself (`O_PATH|O_NOFOLLOW` + `/proc/self/fd`) after `fstat` shows a
  regular file or folder; truncation through an `O_NOFOLLOW` descriptor.
  On Windows, delete and rename go through a handle to the entry opened as
  itself; the new name of a rename is one component relative to the target
  folder's handle (`FileRenameInformation.RootDirectory`).
- *Special files.* Links, devices, FIFOs and sockets (POSIX) and reparse
  points (Windows) are shown as empty files of mode 0. Opening one is
  refused before the host open (and checked again after it: opens are
  `O_NONBLOCK`, so a FIFO swapped in cannot block a vCPU). They can be
  deleted or renamed, which acts on the link itself. SYMLINK and LINK
  return EPERM, MKNOD makes regular files only, setuid/setgid/sticky bits
  are dropped, owner changes are refused.
- *Read-only shares.* Every modifying operation returns EROFS before
  touching the host; files are opened for reading only.
- *Guest memory.* The transport reads each descriptor once into a local
  copy, checks head and `next` against the queue size, treats a chain longer
  than the queue as a loop, refuses indirect descriptors (not offered),
  readable-after-writable and an available index more than a queue ahead;
  every range goes through `gpa_ptr()`/`gpa_read()` with its exact length,
  checked again at copy time; no DMA while bus mastering is off. Any
  violation sets DEVICE_NEEDS_RESET and the device does nothing more until
  reset. Queue sizes must be powers of two up to the device maximum (1024);
  ring addresses are fixed while the queue is enabled.
- *FUSE parsing.* The readable part of a chain is copied out of guest memory
  once (at most 1 MB + 4 KB), then parsed from the copy: the header length
  must cover the header and fit in what was copied, every body field is
  checked against the body length, names must be NUL-terminated inside it,
  WRITE's size must fit in its data. Replies are built in a host buffer
  and written only into the chain's writable ranges, never past them; READ
  and READDIR are capped at 1 MB and at the guest's buffer. Offsets and
  sizes near 2^64 are refused (EINVAL / EFBIG). Directory offsets are
  entry counts, validated by re-reading the listing from the start when
  they do not match.
- *Errors* are fixed Linux errno numbers; no host path or host error text is
  ever sent.

**Testing.** `tests/test_virtiofs.sh` (`make test`, ASan + UBSan): about
760 checks driving PCI, the virtio transport and FUSE as a guest driver
would, including the escape suite: `..`, absolute, `/`-, `\`-containing,
empty, 256-byte and invalid-UTF-8 names in LOOKUP/CREATE/MKDIR/RENAME;
absolute and relative links pointing out (file and folder) and a FIFO
(lookup, open for read/write/truncate, opendir, lookups/creates through
them, setattr, create over them with and without O_EXCL); a folder, an
intermediate folder and a file swapped for links after the guest looked them
up; forged node ids and handles, full node and handle tables, depth limit;
descriptor loops, out-of-RAM and near-2^64 addresses, 4 GB lengths, bad
heads and next indexes, indirect descriptors, readable-after-writable,
runaway available index, zero-length pieces, bus mastering off; FUSE headers
shorter or longer than their buffers, reply buffers too small (guard bytes
checked), every opcode 1-52 with empty and 3-byte bodies; a `,ro` share;
INTx, MSI-X with masking and the configuration interrupt; reset.
`VIRTIOFS_WINE=1` runs the Windows build of the same test (host_fs_win.h)
under Wine; Wine cannot model Windows reparse points or POSIX-semantics
delete, so the Windows link checks there rest on reading, not on a run (see
AGENTS.md). Fuzzing: `tests/fuzz/fuzz_virtiofs.c` (FUSE requests with ids
and handles carried between them, raw descriptor chains, BAR and PCI
configuration writes, resets) over a fresh folder tree per input with a link
and a FIFO in it, checking after every input that the folder outside the
share is unchanged (an escape aborts). Runs (2026-12-17, clang 14,
ASan+UBSan): 11 minutes, 1.29 million inputs (about 1,950 per second), no
crash, no escape, no UBSan report; with the corpus it built, every FUSE
operation is reached (`vfs_dispatch` 488/962 edges, `vfs_op_rename` 70/130,
`vfs_op_readdir` 92/176, `hfs_setattr` 81/150; counts include sanitizer
edges). An earlier 11-minute run (0.67 million inputs, also clean) had a
harness bug that kept INIT from succeeding, so it only exercised the
transport and the pre-INIT refusal.

**Known limits and risks:**

- Requests are served on the vCPU thread under the device lock (SEC-006
  applies): a slow host disk or network folder stalls the guest's CPU and
  every device while it runs.
- Host descriptors: one budget with the NAT (WP-J, D2; ENFILE past it),
  and up to 4096 open per share.
- Hard links made on the host from inside DIR to files outside it are
  followed like any file (a link to the same inode is not distinguishable on
  POSIX); only the host user can make one.
- Mount points inside DIR are crossed (POSIX: no `RESOLVE_NO_XDEV`).
- The POSIX RENAME_NOREPLACE fallback (no `renameat2`) checks then renames;
  a host process could race it (inside DIR only).
- The guest can fill the host disk through DIR unless `,reserve=MB` is
  given (WP-J, D3); there is no per-share quota beyond that floor.
- Windows: names are compared case-insensitively by the host (and, for
  ASCII letters, by vslop's node table, WP-J D4); files that differ only
  in case on a case-sensitive folder can only be reached by one of the
  names.
- Untested with a real guest driver on either OS.

## The virtio GPU (-vga virtio, 2026-12-17)

`-vga virtio` (`src/dev/dev_virtio_gpu.c` on `src/dev/dev_virtio.c`) makes the
std-VGA a virtio-vga: a second, guest-driven way to make vslop allocate
host memory and copy guest memory. It is off unless `-vga virtio` is given.

**Threat model.** The guest kernel is hostile and controls every request
field: resource ids, formats, widths and heights, rectangles, transfer
offsets, backing lists (count, addresses, lengths), scanout and cursor
commands, request and response buffer lengths, and the queue set-up. What
must hold: no host memory read or written outside vslop's own buffers and
guest RAM; host memory use bounded; no crash or hang.

**How it is held:**

- *Requests* are copied with `vio_read()` into a fixed 64-byte buffer
  (the backing list into a buffer of exactly 16 x n bytes, n checked first);
  a request shorter than its command gets ERR_UNSPEC. Responses go through
  `vio_write()`, which writes only what the guest's buffer holds.
- *Resource ids* are looked up in a fixed table of 1024, never used as an
  index; 0 and duplicates are refused.
- *Memory:* each side at most 16384 pixels; pixel buffers (w x h x 4) and
  backing lists count against a 256 MB budget, checked in 64-bit arithmetic
  before allocating (ERR_OUT_OF_MEMORY past it). Freed on unref, detach,
  device reset and machine reset; the fuzz harness aborts if the count is
  not back to zero after a reset.
- *Rectangles* are checked as `x + width <= resource width` (and the same
  for y) in 64-bit arithmetic, so 32-bit wrap-around cannot pass; a scanout
  must lie inside its resource, so drawing never leaves the pixel buffer.
- *Backing:* at most 16384 entries; each must lie in guest RAM when attached
  (`gpa_ptr()`), and every copy checks again with `gpa_ptr()` (RAM may have
  shrunk or the guest may have moved the memory). Host pointers into guest
  RAM are never kept. A transfer's source range (offset + (height - 1) x
  stride + row) is checked against the backing's total length first, with
  the offset compared before any addition.
- *Cursor:* the image is copied at UPDATE_CURSOR into a fixed 64 x 64
  buffer (larger resources: no cursor); positions are clamped, drawing clips
  to the screen.
- *Threads:* commands run on a vCPU thread under the device lock; the
  windows and screenshots draw through `vgpu_render()`, which takes the
  lock itself, so a resource cannot be freed under a reader.

Tested: `tests/test_virtio_gpu.sh` (ASan + UBSan: wrapping rectangles,
offsets up to 2^64-1, backing entries past RAM, wrapping 2^64 and on the
APIC, RAM shrinking under an attached backing, the budget and the resource
limit, short and unknown commands, small response buffers, malformed
chains); fuzz target `virtio_gpu` (`tests/fuzz/fuzz_virtio_gpu.c`): 111,043
runs in 4 minutes on 2026-12-17, no crash, no UBSan report.

## The UEFI variable flash (-bios-vars, 2026-12-18)

`src/dev/dev_pflash.c` is new guest-facing code: with `-bios-vars` the
firmware's variable store (up to 16 MB, usually 128 or 528 KB) is a
memory-mapped device every guest CPU can write, from the firmware and,
through UEFI runtime services or directly, from the OS.

- Bounds: the bus only routes `[FW_BASE, FW_BASE + store)` to it, and the
  chip checks again: every byte of a program is checked against the store's
  length (bytes past the end set the error bit and are dropped); an erase
  needs an offset inside the store and erases its 4 KB block, the store
  being whole blocks; reads past the end return FFh. Access sizes outside
  1..8 are taken as 1. Unknown commands go back to read-array mode.
- No host addresses or other host data are readable: array reads return
  store bytes, the rest return the status register, the two identifier
  bytes or the fixed CFI table.
- Host effects: the guest can make vslop rewrite FILE (the store's size,
  atomically through host_save_file()) at most once a second while it
  keeps writing, or every ten seconds if it never stops - a guest can wear
  the host disk at that rate, no more. A failing save is reported once and
  tried again only after the next write. FILE's contents are what the
  guest wrote; vslop reads them back next time only as store bytes (the
  header is checked for its GUID, signature and length, nothing in it is
  used as a size or offset beyond that length check).
- What the guest gains: a persistent store it could already write in RAM.
  Secure Boot's protection of the store (authenticated variables) is the
  firmware's job; as on QEMU without SMM, an OS kernel can write the flash
  directly and bypass it, so Secure Boot here protects against boot-chain
  tampering from outside the running OS, not against a compromised guest
  kernel. Real PCs (and QEMU with SMM) lock the flash to SMM for that.
- Tested: `tests/test_fw_vars.c` (every command byte with every 15th data
  byte at the store's edges, 8-byte accesses across the end, offsets near
  4 GB), fuzz target `pflash` (`tests/fuzz/fuzz_pflash.c`: no write may
  change a byte outside its own range or the erased block, guard bytes on
  both sides; 2 minutes, 197 new units, no crash, 2026-12-18).

## Background VMs: attach, services (2026-12-18)

Design notes for `-attach`, `-service` and the manager's service install
(feature/background-vms). Not reviewed by a second pair of eyes yet, and
never run on Windows.

- **Who may attach.** The screen section (`Global\vslop-screen-NAME`, else
  `Local\`) and the pipe (`\\.\pipe\vslop-attach-NAME`) get the DACL
  `D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OWNER)`, OWNER being vslop's own user
  or `-attach-owner SID` (checked to be a SID: the string goes into SDDL).
  Anyone who opens the pipe can type into the guest and press its power
  button; anyone who maps the section sees the screen.
- **Squatting.** Another user creating the names first could pose as the
  VM: vslop refuses to start if the section name already exists, and
  creates the pipe with `FILE_FLAG_FIRST_PIPE_INSTANCE`, one instance and
  `PIPE_REJECT_REMOTE_CLIENTS` (tested under Wine: a squatted pipe and a
  squatted `Global\` section both stop vslop). The viewer opens the pipe
  with `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION`, so a fake server cannot
  impersonate the viewer's user. **Known limit:** the viewer does not check
  who owns the pipe's server end; a squatter on a name the VM is not using
  at the time (VM stopped) gets the viewer's keystrokes. Fix later:
  `GetNamedPipeServerProcessId` + compare the process's user with the
  expected one (owner, or the service's virtual account).
- **Input from the viewer** is checked like guest input: message types and
  fields are range-checked (`att_msg_ok()`, unit-tested with hostile
  values); an unknown or short message closes the connection and releases
  every key it held.
- **The screen is read-only for the viewer** (`FILE_MAP_READ`), which
  takes its size from the mapping (`VirtualQuery`) and checks every header
  field against it before copying; the producer never reads the section
  back.
- **The service account** is the per-service virtual account
  `NT SERVICE\vslop-ID`, with its required privileges cut to
  SeChangeNotify and SeCreateGlobal (no SeImpersonate). It gets the VM's
  folder (modify) and the files vm.cfg names (read, or modify for disks,
  TPM state, writable shares and floppies); the elevated step refuses write
  access inside `%WINDIR%`, Program Files, or to a whole drive. **Known
  limit:** vm.cfg is writable by its owner, so the owner can later point
  the service at any file the virtual account can reach - only files that
  account may already read or was granted; this does not reach other
  users' files unless they are readable by "Authenticated Users"-style
  groups already. The service's command line is fixed at install; changing
  vm.cfg's disk needs a reinstall to get access to the new path.
- **The elevated step** (`vslop-manager.exe --service-install DIR SID`)
  trusts only DIR and SID from the unelevated caller; it reads vm.cfg
  itself and shows the full plan before doing anything. It is the
  administrator's own UAC prompt that approves it.

## Snapshot files (2026-12-18)

`snapshot load NAME` (`src/core/vslop_snap.c`, `src/core/vslop_snap_dev.c`) reads a
file from `-snapdir` or the working folder into the running machine. The
file is untrusted input: whoever can put a file there, or a token holder
on the control port choosing which file, controls every byte.

**How it is held:** NAME is a bare file name (no path, no Windows device
name). Every field is read at an explicit width through `SnapRd`, which
refuses reads past its end; section lengths are compared as
`len > r.n - r.i` (no wrap). Counts and sizes are checked against this
machine before use: RAM size, number of PCI functions, vCPUs, queues,
MSI-X vectors, the virtio-gpu budget (256 MB, 64-bit arithmetic), every
backing entry inside guest RAM, the scanout inside its resource, the
cursor and xHCI ring indices in the ranges the devices themselves keep,
the IDE block size. PCI configuration takes only the bits a guest could
write (wmask) and the status register; read-only bytes stay this
machine's. A first pass checks the whole file and changes nothing if
anything is wrong. Guest addresses restored into devices (rings, queues)
are used through `src/core/guest_mem.h` as always.

Tested: `tests/test_snapshot.c` (ASan + UBSan; 3000 randomly damaged and
cut files, a backing outside RAM refused with nothing applied); fuzz
target `snapshot` (`tests/fuzz/fuzz_snapshot.c`: raw sections, and edits
to a valid snapshot; checks a refused file leaves RAM unchanged):
328,813 runs in 10 minutes on 2026-12-18, no crash, no UBSan report.

Since 0.3 (no RAM limit, more devices): the file's size is bounded before
anything is allocated for it (this machine's RAM + 1 GB); the control
port's load (`snap_open()`) reads everything but the RAM's bytes, checks
it all, and only then reads the RAM into guest memory in 1 GB pieces, so
a refused file never touches RAM; a read that fails in the RAM marks the
machine crashed (fail closed: it does not run half-loaded). The new sections (VNT0 network cards, DRV0 and
VBX0 extra drives) compare every count, model, place and size with this
machine's and parse virtio transports through the same `snap_get_vio()`
as before, into copies applied only in the second pass. The fuzz
target's machine has two cards (one a running virtio-net) and two extra
drives.

Live snapshots (0.3, `-config` VMs): `snapshot save/load NAME` on the
control port become disk snapshots with the running state
(`dsnap_live()`, `src/disk/disk_snap_ops.c`). The state file is
`Snapshots/{UUID}.state`, named by the snapshot's `state =` line in
snapshots.cfg; a state line is used only when it is exactly vslop's own
name inside the VM folder (`dsnap_state_ok()`, AUD-02/03), and the file
is parsed as any snapshot file, with section DSN0 tying it to its
snapshot (id and file UUID): a state file under another snapshot, or a
live snapshot's state loaded by file name, is refused. A restore reads
and checks the whole state file before any disk changes; a failure
after the commit (a disk that cannot switch, a state that cannot apply)
stops the machine as crashed rather than run it on disks that no longer
match (fail closed). Cleanup deletes only `Snapshots/{UUID}.state`
files that no snapshot names and that start with the snapshot magic.
Tested: `tests/test_disk_snap.sh` section 7 (refusals, 22 crash points),
`tests/test_live_snap_linux.sh` (KVM).


## Disk safety and TRIM (2026-12-18)

New guest input: the DATA SET MANAGEMENT (TRIM) range list, read from guest
memory by the IDE bus master or the AHCI PRDT (`ata_trim()` in
`src/dev/dev_ata.c`). At most `ATA_DSM_MAX` (8) 512-byte blocks per
command (count 0 or more is aborted, as is DSM without the TRIM bit); every
entry is checked against the disk's size (`lba > nsec || cnt > nsec - lba`,
no wrap) before any is applied, so a bad list changes nothing. Read-only
images, the older images of a VDI chain and in-memory overlays are never
trimmed; a VDI trims whole blocks only. A trimmed VDI block in a
differencing image is marked ZERO, so it cannot expose the parent's (older)
data in place of what the guest discarded. Host side: `host_punch()`
releases only ranges inside the image file.

A held write keeps the command busy; while held the guest can only reset
the controller (IDE SRST, AHCI port stop/reset), which drops it. The
machine pause it causes is the control port's (SEC-006 applies as before).
Tested: `tests/test_disk_guard.sh` (bad ranges, oversize lists, LBA
2^48-1), fuzz targets `ide`, `ahci` (DSM reachable) and `vdi` (discard
mixed with writes).

## Resource budgets and locks (WP-J, 2026-12-19)

Items D2, D3, D4, D7, D14, D15, D21, D23, D25, D26 of
`docs/REVIEW_PLAN.md`: host resources a guest can use up, and work it can
make vslop do while holding the device lock (SEC-006).

- **D23, TPM commands off the lock** (`src/dev/dev_tpm.c`, "The command
  worker"): the CTRL_START write copies the command and hands it to a
  worker thread; START reads 1 until the response is back (the CRB "still
  running" state drivers poll for). The worker never takes the device
  lock; who owns libtpms, the buffers and the permanent state is decided
  by one atomic state (idle / running / done), and reset, snapshots and
  the state-file retry wait for a running command first. A guest's RSA
  key generation no longer stops the other CPUs or the window.
  `tests/test_tpm.sh` (worker and inline; ASan, TSan).
- **D14/D15, AHCI** (`src/dev/dev_ahci.c`, "Who runs a command"): one PxCI
  write could run 32 commands of up to 64 MB each under the lock. A write
  now runs at most 4 MB of its port's commands itself; the rest goes to a
  worker thread that moves 4 MB per lock hold and lets go between chunks
  and commands. A port reset, ST off, COMRESET, HBA or machine reset or a
  snapshot load while it has let go makes it drop the command untouched
  (a generation number per port). The command-table copy (1 MB, static,
  shared by every port) and the data buffer are per port. Held writes
  (disk_guard) are unchanged in behaviour. `tests/test_ahci_worker.sh`
  (real threads and lock; ASan+UBSan and TSan), and on KVM
  `tests/test_disk_safety_linux.sh` part 4 (Linux, 2 CPUs, 10 MB commands
  through the worker, data checked).
- **D2, one descriptor budget** (`src/core/fd_budget.c`): virtio-fs's open
  files and directories (all shares) and the NAT's sockets count against
  one limit: Linux's RLIMIT_NOFILE (raised towards the hard limit, at most
  16384) less a quarter for vslop's own files, Windows 16384. virtio-fs
  answers ENFILE past it; the NAT treats it as its own cap (the quietest
  connection goes if quiet long enough, else the new one is reset; UDP:
  the quietest socket goes). `tests/test_virtiofs.sh`, `tests/test_nohost.sh`.
- **D3, a share's free-space floor:** `-share TAG=DIR,reserve=MB` makes
  writes, file growth, CREATE, MKNOD and MKDIR answer ENOSPC while DIR's
  drive has less than MB free (looked at once a second, and again before
  the floor would be crossed). Off by default: without it the guest can
  fill the host drive through a writable share.
- **D4, case on Windows:** node names are compared with ASCII case folded
  where the host ignores case, so `FOO` and `foo` are one node (an unlink
  through one name no longer leaves the other looking alive). Non-ASCII
  case pairs still make two nodes (a stale entry, nothing worse).
- **D25, display:** the VGA registers and palette are copied under the
  lock before a window draws; pixels are read without it as before.
- **D26:** `LOCK()`/`UNLOCK()` count the calling thread's holds
  (`plat_lock_depth`); INT 15h AH=86h lets go of the lock only when it is
  held exactly once (otherwise it does not wait).
- **D7, D21:** virtio-gpu's backing list keeps only the entries it counts;
  fw_cfg's read position stops at 2^32 - 1 instead of wrapping.

## I/O device fixes from the external review (WP-E2, 2026-12-18)

Items D5, D6, D8, D12, D13, D16, D17 of `docs/REVIEW_PLAN.md`. None
reached host memory before the fix; each is a wrong model or unbounded
work under the device lock. Each fix has a test that fails without it
(except D5, a test fix, and D8, whose lock time no test measures).

- **D6, virtio-net `gso_size`** (`vnet_segment()`): now refused below 64
  (`VNET_MSS_MIN`), as the e1000e's MSS (SEC-006); a 64 KB packet was up
  to ~8000 segments under the lock. Real stacks send at least 536 (IPv6:
  1220); the NAT advertises 1460. `tests/test_virtio_net.sh`.
- **D12, e1000e TSO header length:** a TCP context needs `hdrlen >= tucss
  + 20` (UDP 8); shorter ones are sent unsegmented like other malformed
  contexts (bytes past the header were treated as TCP header, inside the
  buffer). New `tests/test_e1000e.sh`.
- **D13, xHCI with no device context:** a slot whose DCBAA entry is 0 has
  no endpoints; Configure/Evaluate/Reset/Stop Endpoint, Set TR Dequeue and
  Reset Device answer Context State Error, doorbells are ignored (they
  wrote "contexts" at guest-physical 0). `tests/test_xhci.sh`, reproducer
  `tests/fuzz/repro/xhci-no-device-context`.
- **D16, IDE selection:** every change of `sel` goes through
  `ata_select()`, which drops the command under way (PIO and bus-master
  DMA): device switch (SEC-003), SRST and EXECUTE DEVICE DIAGNOSTIC (a DMA
  waiting for the start bit ran after them). `tests/test_disk_guard.sh`,
  reproducer `tests/fuzz/repro/ide-dma-pending-reset`.
- **D17, `disk_rw()`:** refuses a count whose byte length overflows 32
  bits itself, whatever its callers checked (2^32 - 1 sectors became a
  4 GB - 512 byte host write from the caller's buffer).
  `tests/test_disk_guard.sh`.
- **D8, virtio-gpu render** (SEC-006): the window's thread copies the
  scanout rows and the cursor image under the lock and converts them after
  it; `vgpu_size()` reads the scanout under the lock (it did not). TSan
  run in `tests/test_virtio_gpu.sh` (render thread against transfers,
  flushes, cursor moves and scanout switches).
- **D5:** `tests/test_virtiofs.c`'s readdir check no longer depends on the
  host's directory order.

## virtio-blk (-hd-bus virtio, 2026-12-19)

`src/dev/dev_virtio_blk.c` takes requests from guest memory on the
shared virtio transport (descriptor chains already bounded and checked
there; no INDIRECT descriptors offered). What the device itself checks:

- Every byte count is whole sectors, at most 64 MB a request, and
  `lba > nsec || count > nsec - lba` (no `lba + count` that can wrap,
  SEC-008's lesson). Guest buffers are reached only through
  `gpa_ptr()`/`vio_read()`/`vio_write()`; a range that does not resolve
  whole goes through a 1 MB bounce buffer piece by piece.
- DISCARD and WRITE_ZEROES: at most 64 ranges a request, each checked
  as above and against the advertised maxima, all checked before any
  is applied; flags other than UNMAP (and UNMAP on DISCARD) refused;
  not offered, and refused, on a read-only disk. WRITE_ZEROES without
  UNMAP writes zeros (no sparse-hole shortcut the guest did not ask for).
- The status byte is the chain's last writable byte; a chain too short
  for a header and a status is a broken device (`vio_bad()`), as in the
  other virtio devices; unknown request types answer UNSUPP.
- Work per kick is bounded (SEC-006): at most 32 MB or one queue's worth
  of requests, the rest continued from `machine_poll()` on CPU 0, so a
  guest cannot hold the device lock for a whole queue of 64 MB requests.
- A refused host write (full drive) holds the request and pauses the
  machine through disk_guard, as AHCI and IDE do; the guest never sees
  the I/O error. A snapshot is refused while a request is held.

Tested: `tests/test_virtio_blk.sh` (hostile requests: wrapping and
out-of-range LBAs, partial sectors, oversized and empty range lists,
bad flags, read-only writes, short chains, a host drive that refuses
writes; ASan+UBSan) and fuzz target `virtio_blk` (5 min, 3 M runs,
clean; reproducers in `make test`).

## Guest agent: clipboard and file transfer (-agent, 2026-12-18)

`-agent` (on by default with `-guest-tools`; `-noagent` turns it off;
**since 2026-12-19 on by default for every VM**, `-agent off` turns it
off, still off under `-profile secure` unless `-agent`, so the port and
the host side below are now part of every VM's attack surface, and files
from a guest that runs an agent land in `vslop-transfer` in the working
folder unless `-agent-files` says otherwise) adds a virtio-serial port (`src/dev/dev_virtio_serial.c`) and a host-side
agent (`src/ctl/agent.c`, `src/ctl/agent_proto.c`) that exchanges the
clipboard and files with a program in the guest. Design:
docs/GUEST_AGENT.md. The guest, and so every byte on the port, is
untrusted; the guest agent is untrusted too (any guest process able to
open the port can speak for it).

What a guest could try, and what stops it:
- **Device rings**: chains read through `src/core/guest_mem.h` only;
  descriptor counts bounded by the queue size; a transmit chain over
  1 MiB + 4 KiB is not read at all and ends the session; at most 128
  chains per kick (the rest on the next poll); control messages checked
  for length, port id (only port 1 exists) and event; unknown events
  ignored.
- **Protocol**: fixed 8-byte header; body length checked against
  `AGP_BODY_MAX` (1 MiB + 16) before any buffer is used; a wrong magic or
  length breaks the session (everything ignored until the guest reopens
  the port); clipboard text must be valid UTF-8 without NUL and at most
  1 MiB; the HELLO's name is display-only (non-printable bytes shown as `?`).
- **Writing host files**: only into `-agent-dir` (default
  `vslop-transfer` in the working folder), through the shared folders'
  `hfs_*` contract: one name relative to the folder's handle, links and
  reparse points never followed, `O_EXCL`/`CREATE_NEW`. The guest's name
  is cleaned (`agp_name_clean()`: separators, `:` (no NTFS streams),
  Windows' forbidden and reserved names, control and bidi characters,
  trailing dots/spaces, 200 bytes); data goes to a hidden partial file and
  gets its name at the end only if the size matches; an existing file is
  never replaced (`name (1).ext` ...). Budgets: one file at a time, 16 GiB
  per file, 64 GiB per run, never below 2 GiB free; the partial file is
  removed on any error, cancel, session end or reset.
- **Reading host files**: only the host side chooses what goes to the
  guest - a file dropped on the window by the user, or `drop NAME`, a bare
  name inside `-agent-dir`, from a control-port token holder; links are
  not followed; folders are refused.
- **Clipboard to the guest**: sent only while the vslop window has the
  focus (on a change then, and when it gets the focus), so text copied in
  other host programs (passwords) does not stream into the guest. The
  control port's `clipboard set` sends on request.
- **Clipboard from the guest**: put on the host clipboard only while the
  window is focused or within 2 s of losing focus; never executed or
  interpreted. A guest can still put misleading text there for the user
  to paste (as any web page can); `-agent-clip to-guest` or `off` stops it.
- **Nothing runs**: neither side opens or runs a received file (the
  Windows guest agent opens the Downloads\vslop folder, not the file).
- **Snapshots**: the device's section is checked like the others; a
  snapshot is refused while a transfer runs or a message is half-sent.

Guest side: `vslop-agent` (tools/guest-agent/) treats the host as
untrusted in the same way (the same decoder and name cleaning; Linux:
`openat` + `O_EXCL|O_NOFOLLOW` and `linkat` to name the file; Windows:
`CREATE_NEW` + `MoveFileExW` without replace). Its local command channel
(`vslop-agent send`) is a Unix socket in `$XDG_RUNTIME_DIR` with the
peer's uid checked (Linux) or `WM_COPYDATA` to a window in the user's
own session (Windows). The Windows agent is unsigned; install.ps1 puts
it under Program Files (Administrators-only writes) and starts it at
logon, not elevated.

**Protocol 2 (0.4): addresses, shutdown, clock.** New guest-controlled
inputs: the INFO list (the guest's interfaces) and REPLY (the answer to
a shutdown or clock request). What a guest could try, and what stops it:
- **A crafted list**: `agp_parse_info()` reads it field by field against
  the body length: at most 16 interfaces, 8 addresses each, names of
  1-63 bytes, MAC 0 or 6 bytes, family 4 or 6, prefix within 32/128,
  nothing left over; anything else ends the session. Names are cleaned to
  printable ASCII without spaces or `;` before the host keeps them; the
  manager and `vslop show` take only address tokens out of the text
  (`mgr_agent_ips()`), so no guest text reaches a terminal or window.
- **Answers nobody asked for**: each kind (list, shutdown, clock) has at
  most one request waiting, with an id; an answer counts only with that
  id and type, everything else is dropped and counted. Answering makes
  the host act on nothing it did not ask for; a flood costs the guest's
  own queue (128 chains per kick, as before).
- **Holding the host up**: the host waits for an answer at most 3 s, on
  the control thread or the service handler, never on the vCPU thread.
  A shutdown the agent agreed to and did not carry out is followed by
  the power button 30 s later and the switch-off timer as before, so an
  agent that lies about shutting down gains nothing; a silent or old
  agent gets the button at once. Never weaker than the button alone.
- **The clock**: only the host sends the time (UTC, range-checked by
  the guest agent); it is sent at most every 10 s, after a snapshot load,
  a resume, a poll gap or a host clock jump. A protocol 1 agent is never
  sent the new requests.
Guest side: the agent runs no command the host names; shutdown is one of
two fixed actions, clock values outside 2000..2200 are refused, and
`--no-power`/`--no-time` turn them off.
In the guest, `install.ps1` grants the desktop user one right,
`SeSystemtimePrivilege`, through LSA: that one account, only when it does
not hold it already, recorded under `HKLM\SOFTWARE\vslop-tools` so that
`-UninstallAgent` removes exactly what was added (`-NoClock` skips it).
That user's programs may then set the guest's clock, which a guest
administrator chooses by running the installer; Linux has no automatic
grant (`setcap cap_sys_time` is a documented opt-in).

Tested: `tests/test_agent.sh` (ASan + UBSan, 2086 checks since protocol
2 incl. hostile lists - every truncation, 17 interfaces, 9 addresses, bad
lengths, families and prefixes - unasked answers and a flood, wrong ids;
before it 1889 checks incl. hostile
control messages, oversized chains, bad names, size lies, partial files);
fuzz target `agent` (device + agent, files really written): 1.26 M runs
in 5 minutes on 2026-12-18, no crash, no UBSan report.

## The secure profile and virtio-input (2026-12-19)

`-profile secure` (`src/core/profile.c`) is attack-surface reduction:
every device model a guest can reach is code a hostile guest can probe,
and most of vslop's findings so far were in the legacy models (IDE,
AHCI, xHCI, the built-in BIOS's INT 13h). Under the profile the machine
does not register them at all - their port and MMIO handlers are not on
the bus, their PCI functions do not exist - so their code cannot be
reached from the guest, whatever bugs it has. What is left for the guest:
- the platform: PIC, PIT, I/O APIC, CMOS, the PCI host and ISA bridges,
  ACPI PM, fw_cfg, the firmware's flash (UEFI only: `-bios` is required;
  the built-in BIOS's INT handlers are never entered), i8042 (reset line,
  OVMF's keyboard), COM1, port E9h;
- virtio over PCI (`dev_virtio.c`, one transport with one set of ring
  checks) with virtio-gpu, virtio-input and, with `-net user`,
  virtio-net; the NAT with `restrict=internet` (no host, no LAN);
- AHCI only when a CD-ROM is given (read-only ATAPI; an OS install needs
  it), and `-share` only read-only, the TPM only with `-tpm`.
Nested virtualization (off by default, `-nested` turns it on) is refused
under the profile (`-nested off` accepted), and the default TPM is off
there: nested virtualization hands the guest the host hypervisor's VMX/SVM
emulation (KVM's or Hyper-V's nested code, a past source of escapes), so
an untrusted guest outside the profile should not get `-nested` either.
Refused under the profile: `-usb`, `-ide`, `-fda`, `-vga std`, `-nested [on]`,
`-noapic`, `,host`, `model=e1000e`, writable shares, `-control` or
`-serial tcp:` on any address but 127.x (loopback is kept, with a
warning: any local program can connect; `-control` has its token,
`-serial tcp:` none). The guest agent runs only with `-agent`, and its
file transfer only with `-agent-files`. The hard disk needs virtio-blk
(not merged yet), so `-hda` is refused for now. What it does not do: it
does not itself sandbox the vslop process (the process sandbox, next
section, is always on, with or without the profile), and the virtio models are
as trusted as their fuzzing: dev_virtio, virtio-net, virtio-gpu and
virtio-input have fuzz targets.

virtio-input (`src/dev/dev_virtio_input.c`) takes from the guest only
the rings, `select`/`subsel` (two bytes that choose among fixed answers,
built in a zeroed buffer) and status-queue buffers (given back unread).
Event buffers shorter than 8 bytes or read-only are given back empty.
Events wait in a fixed queue of 256 per device; a guest that stops
taking them loses newer input (counted in `stat`), never memory, and a
key press is only queued while its release fits, so no key stays held.
Tests: `tests/test_virtio_input.sh` (ASan+UBSan, every select/subsel,
hostile buffers, looping chain, snapshot cuts), fuzz target
`virtio_input`.

## virtio-rng (2026-12-20)

`-rng` (on by default, also under `-profile secure`) adds one more virtio
device the guest can reach (`src/dev/dev_virtio_rng.c`). Attacker: the
guest (the request queue and its buffers, from several vCPUs; the device
works under the device lock). What it takes from the guest: the ring
(dev_virtio.c's checks: chain length, loops, an index running ahead,
addresses through guest_mem.h) and the buffers' lengths; it never reads
their contents. A read-only or empty buffer is handed back with 0 bytes.
Work per doorbell is bounded (64 buffers, 64 KB) and so is the total
(1 MB/s, a 64 KB bucket): a guest asking without pause costs the host at
most that much of `host_random()`, and what waits is served from the poll.
No allocation, no thread. If the host's random source fails, nothing is
given (the request goes back into the ring), never weaker bytes. The
buffer the bytes pass through is cleared after each round. Tests:
`tests/test_virtio_rng.sh` (ASan+UBSan: hostile buffers, looping chain,
an index far ahead, a bad queue size, the full queue of 64 KB buffers),
fuzz target `virtio_rng` (it also checks no buffer gets more than 4 KB
or more than it holds).

## The process sandbox (WP-H, 2026-12-19; always on)

Defence in depth for F6/S4 (docs/REVIEW_PLAN.md): every device model runs
in the vslop process, so a guest that finds a memory-safety bug in one
gets the process. The sandbox takes away what vslop does not need once
the guest runs. It is always on: the owner decided (2026-12-19) that it
is not an option, so `-sandbox` is refused on the command line and by
vslop_mgr.py, and a `sandbox = ...` line in an older `-config` file is
ignored with a one-line note (the VM still starts, sandboxed). It is
reduced only where a technical reason forces it (the Linux SDL window and
`-audio host`, below; said in the start-up line and `stat`), and each
step the OS refuses is a note, not an exit - neither is an off switch a
guest or a config file can reach. The platform-free part (the paths
the options name, status line) is `src/core/sandbox.c`; the work is in
`src/host/sandbox_posix.c` and `src/host/sandbox_win.c`. Every step fails
soft: a refusal is a note in the status line (printed at start, in
`stat`), never an exit.

**Linux** (`vslop_kvm.c` calls it after setup, before the first
`machine_reset()`):
- `PR_SET_NO_NEW_PRIVS`.
- Landlock (ABI probed; 1-5 handled): the rule set is made before the
  first thread starts and every thread enters it (Landlock is per thread:
  threads started before the main thread enforces it - the TPM worker,
  the control and serial listeners - enforce it themselves in
  `host_thread()`; later ones inherit it). Allowed paths: the folders of
  `-tpm` and `-bios-vars` (write, make, remove files, not read: they
  are read at start-up and saved as NAME.RANDOM.new, then renamed;
  AUD-23), each `-share` (read-only shares read-only;
  writable ones also make/remove folders and rename within), `-snapdir`
  with `-control` (default: the working folder), with `-control` and
  `-config` and a writable disk the VM folder (read, write, make and
  remove files: live snapshots' snapshots.cfg, `Snapshots/` images and
  state files; its `Snapshots` folder is made at start, so no folder
  rights; 0.3), the guest agent's folder
  (the default `vslop-transfer` is made at start so a rule can name it),
  `-screenshot`'s folder (`-audio wav:FILE` needs none: the file is
  opened before the rules apply), the local control/serial sockets' folder
  (remove only: the socket file at exit), and read-only
  `/etc/resolv.conf`, `/etc/localtime`, `/dev/urandom`. Nothing else is
  reachable by path - not `$HOME`, not `/etc/passwd`, not other images.
  Files opened before (disk images, `/dev/kvm`, firmware, kernel, the
  guest tools disc) keep working. ABI 4+: binding a TCP port is refused
  (the listeners bound theirs before). The list of paths has no fixed
  size (it was 48, the rest dropped with a note; AUD-23); if it cannot
  grow, vslop stops.
- seccomp-bpf (x86-64; TSYNC, so every thread): an allow-list of about
  110 system calls, found with `strace -f -c` on guest runs and then the
  whole guest test suite run with `VSLOP_DEBUG=sandbox` and
  `VSLOP_SANDBOX_LOG` collecting every call the list would have blocked
  (in a `make SANDBOX_DEBUG=1` build; below).
  Argument checks: `mmap`/`mprotect` never with `PROT_EXEC` (no new
  code); `ioctl` only KVM's (type 0xAE) and nine terminal/socket requests;
  `clone` only with `CLONE_THREAD` (`clone3` gets ENOSYS, glibc falls back);
  `socket` only `AF_INET` (no netlink, packet or Unix sockets); no
  `listen` and no `bind` (AUD-23: every listener exists before, and
  `-net user,nohost`'s "is this the host's address" test asks with a
  connected UDP socket's source address instead of `bind()`; so no
  chosen port can be bound on any Landlock ABI, UDP included - the
  ephemeral port a `connect()`/`sendto()` gets, as the NAT's own sockets
  do, remains); `tgkill`
  only to this process; `prlimit64` only on itself; `rt_sigaction` for
  SIGSYS kills (the reporting handler cannot be replaced). Not allowed,
  among others: `execve`/`execveat`, `fork`/`vfork`, `ptrace`,
  `process_vm_*`, `kill`, `prctl`, `socketpair`, `memfd_create`, `bpf`,
  `unshare`, `mount`, `mknod`, `symlink`/`link`, x32 calls, other
  architectures. A blocked call raises SIGSYS: the handler writes one line
  naming it and ends vslop with exit code 159 (128 + SIGSYS).
  The log mode exists only in a developer build (`make SANDBOX_DEBUG=1`,
  `-DSANDBOX_DEBUG`; `-version`'s features line says `sandbox-debug`):
  there `VSLOP_DEBUG=sandbox` at start makes the handler log the call
  once and make it itself from one fixed `syscall` instruction the filter
  lets through - for finding a missing entry; it is not a sandbox then.
  A default build has neither the mode, nor that instruction, nor the
  filter's exception for it; `VSLOP_DEBUG=sandbox` and
  `VSLOP_SANDBOX_LOG` do nothing there.
- With the SDL window (`-display sdl`) and with `-audio host` (ALSA) only
  no-new-privileges applies: SDL's video and input back ends and ALSA's
  plugins load libraries and open device files at run time.

**Windows** (`vslop.c` calls it after the listeners, pipes and files are
open and before the first `WHvCreatePartition()`, which therefore runs
under all of it, as it does again at every reset):
- a job object with vslop alone in it: one active process (no child
  processes), kill on close, UI limits that leave the window and the
  clipboard alone (no desktop switching, display settings, ExitWindows,
  SystemParametersInfo changes);
- `SetProcessMitigationPolicy`: no dynamic code, strict handle checks,
  extension points off, no images from remote shares or with the low
  label (System32 preferred), system fonts only, no child processes;
- every token privilege removed except SeChangeNotifyPrivilege.
Not done: an AppContainer, a restricted token or a low integrity level.
Each needs vslop to restart itself inside the restricted context, the
-tpm/-bios-vars/snapshot/agent/share writes go to the owner's
medium-integrity folders, and whether `WHvCreatePartition()` works from an
AppContainer is not documented by Microsoft; it needs an experiment on the
bench first (docs/CODING.md 4.3). Also not done: win32k lockdown (the
window, clipboard and tray icon need win32k) and Microsoft-signed-only
images (a MinGW build and antivirus DLLs would be refused). On Windows
the sandbox therefore limits what an escaped guest can start, load and
inject, not which of the user's files it can open.

Tests: `tests/test_sandbox.sh` - the unit part (ASan+UBSan), the Windows
code under Wine (which accepts the calls without enforcing them), and on
KVM: a Linux guest boots with it, `stat` shows it, snapshots go into
`-snapdir`, the `-tpm` file is written; `VSLOP_DEBUG=escapetest` (or the
control port's `debug escapetest`) is refused `/etc/passwd` and stopped at
`execve` (exit 159), also with `VSLOP_DEBUG=sandbox` and a `-config`
file saying `sandbox = off` (ignored, with its note); `-sandbox off` is
refused; a `make SANDBOX_DEBUG=1` build (into build/sandbox-debug) logs
the call and lets it through. Every guest test in `make test` (and
test_net, test_iso_boot, test_virtiofs_linux) runs with the sandbox on; all
passed (2026-12-19; the OVMF Secure Boot and TPM PPI guest parts were
skipped here for want of Ubuntu's kernel in build/ubk).
On WHP (2026-12-19, through the instance manager): all six mitigations,
the job object and the privilege removal applied; a Linux guest (`-kernel
-smp 2 -net user`, control port, serial over TCP) ran, reset (a new
partition under the mitigations) and powered off; Ubuntu 24.04 live
through OVMF (`-m 4096 -smp 2 -usb -net user -vga virtio`, in a window)
reached its desktop and powered off; the escape probe's
program start was refused with ERROR_CHILD_PROCESS_BLOCKED (367) and its
executable memory with ERROR_DYNAMIC_CODE_BLOCKED (1655).

## Large pages for guest memory (-mem-pages, 2026-12-19)

Off by default (`-mem-pages small`); `large` or `auto` asks for it
(docs/USAGE.md "Large pages for guest memory").

- **Windows: SeLockMemoryPrivilege.** `VirtualAlloc(MEM_LARGE_PAGES)`
  needs the "Lock pages in memory" right, which an administrator grants to
  an account (secpol.msc). vslop never elevates and does not need
  administrator rights; when the account holds the right, vslop enables it
  in its token for the one allocation of guest RAM (in `host_setup()`,
  before the devices, the control port and the sandbox), then removes it
  from the token (`SE_PRIVILEGE_REMOVED`, not merely disabled) whatever
  the result, so a guest that escaped into the process cannot use it. The
  sandbox's privilege removal afterwards finds it gone already. Without
  `-mem-pages`, vslop does not touch the right (an account that holds it
  keeps it in the token until the sandbox removes every privilege). What
  granting the right means for the owner: any program that account runs
  can lock memory, i.e. take physical RAM that Windows cannot page out;
  that is a resource risk for the machine, not a way to more privileges.
- **Locked memory.** Large pages are locked: the VM's whole RAM is taken
  at start and stays resident, never written to the page file. A large
  `-m` with large pages can starve the host of memory in a way normal
  pages (which Windows can page out) cannot; the size is still the
  owner's `-m`, not the guest's choice. A guest's memory never reaching
  the page file is, if anything, better for its secrets.
- **Linux: transparent huge pages.** `madvise(MADV_HUGEPAGE)` on the RAM
  buffer, no privilege; the seccomp list already allows `madvise` (the
  call is made before the sandbox anyway). `stat` reads `/proc/self/smaps`
  through a descriptor opened before the sandbox (Landlock gets no new
  path).
- **Guest-visible:** nothing. The guest sees the same RAM; the page size
  is the host's and the hypervisor's business.

## Hyper-V enlightenments (-hyperv, 0.4, 2026-12-20)

Off by default (`-hyperv` turns it on; docs/HYPERV_ENLIGHTENMENTS.md).

- **Who can attack it:** the guest, through the synthetic MSRs, the
  hypercall page and hypercalls, SynIC's message and event pages and the
  synthetic timers; a vm.cfg the user opens, through the `hyperv` value.
- **What implements it:** the hypervisor, not vslop. On WHP every
  enlightenment is Microsoft's code behind the synthetic processor features
  vslop asks for (src/vslop.c `hyperv_enable()`); vslop parses nothing the
  guest writes to them. On KVM the kernel implements them; the only guest
  input vslop sees is `KVM_EXIT_HYPERV` (`hyperv_exit()`): a SynIC MSR
  write (nothing to do) or a hypercall KVM leaves to user space, answered
  "invalid hypercall code" with a rate-limited note - never a crash or
  `die()`, no allocation, no guest memory read. So the attack surface
  added is the hypervisor's own Hyper-V interface, which Microsoft's and
  KVM's guests already face; vslop's own code gains no guest-driven loop.
- **The option's value** (command line, or vm.cfg: a file the user opens)
  is parsed by `hv_parse()` (src/core/cpu_hyperv.h): at most 200
  characters, copied into a fixed buffer, only known names, each once;
  a refusal quotes the bad word (at most 40 characters) only when it is
  plain a-z, 0-9 and '-', so no terminal control reaches stderr from a
  vm.cfg (CODING 2.10 without term_filter: nothing else is shown). Random
  input in `tests/test_hyperv.c` under ASan/UBSan.
- **Fail closed:** a named list the host cannot give whole refuses to
  start; only `on` (a request for "what you have") is narrowed.
- **Snapshots:** refused while it is on (`snap_hyperv_refused()`), because
  the state lives in the hypervisor and a snapshot would silently drop it.
- **Trusted:** what the guest can reach through the enlightenments
  (hypercalls handled by the hypervisor) is Microsoft's documented Hyper-V
  guest interface, the same that Hyper-V's own VMs have; vslop adds
  nothing to it.

## Sound: the HD Audio controller (-audio, 2026-12-19)

`src/dev/dev_hda.c` is an emulated DMA device: the guest gives it guest-
physical addresses (CORB, RIRB, position buffer, descriptor lists, sound
buffers) and lengths, and the device reads and writes them on its own
schedule. Off by default, and refused by `-profile secure` for that
reason. The rules it follows:
- Every guest-memory access goes through `guest_mem.h` (`gpa_read`,
  `gpa_write`) with the length checked against RAM; an address outside
  RAM is never followed. Base + offset sums are checked for wrapping
  before use (a list at 2^64 - 128, a buffer ending past 2^64).
- Descriptor entries are copied before use (no double fetch). A list
  outside RAM, an entry pointing outside RAM, or a list whose every entry
  is empty stops the stream with a descriptor error (DESE) - it does not
  spin. CBL 0 never runs.
- Work per call is bounded (SEC-006): a stream moves at most 256 KB and
  512 descriptor entries per poll or LPIB read, and at most 100 ms of
  host time (a paused machine skips time, it does not catch up); a CORB
  write runs at most 256 verbs; a CORB outside RAM sets CMEI and stops
  the CORB, a RIRB outside RAM drops the responses (rate-limited log).
- Sample formats, channel counts and codec parameters come from fixed
  tables; reserved encodings are clamped. A partial frame across buffer
  entries goes through a fixed 64-byte buffer (the largest frame, 16
  channels x 4 bytes).
- The guest cannot make the host allocate: the ring to the sink is a
  fixed 16384 frames; a guest that writes faster than the host plays
  loses its newest sound, never memory. The sink thread touches only the
  ring (single producer, single consumer, two atomics) and its own state.
- `-audio wav:FILE` writes only FILE, at most 2 GB. `-audio host` on
  Linux loads ALSA's plugins (PulseAudio/PipeWire), which need more than
  the sandbox's seccomp list, so the sandbox falls back to "no new
  privileges" for that run (as for the SDL window); `wav:` and `none`
  keep the full sandbox. On Windows waveOut is opened before the
  mitigation policies apply.
- Snapshot section HDA0: every value range-checked before anything is
  applied (ring pointers, LVI, descriptor index and offsets, the partial
  frame's length against the format, amplifier steps, base alignment).
Tests: `tests/test_hda.sh` (ASan+UBSan, hostile lists, buffers and
command rings, 200000 random register accesses, snapshot cuts), fuzz
target `hda`.

## Screenshots and recording (2026-12-19)

`src/host/host_record.c` and its encoders take pictures and sound the
guest produced and write files on the host. What the guest controls: the
picture's content and size (its display mode) and the sound's samples
and timing; it cannot start, stop or name a recording. The rules:
- File names from the control port (`screenshot NAME`, `record start
  NAME`) are bare names checked as snapshot names are (`snap_name_ok`: no
  separators, no `..`, no device names), in the capture folder only.
  Every file is created exclusively (`O_EXCL` / `CREATE_NEW`; never
  replaces or follows an existing file) and made owner-only (0600; the
  private ACL `-tpm` uses).
- Sizes are fixed when a recording starts (at most 3840x2160); a guest
  mode change is scaled into that size, so the guest cannot make the
  recorder allocate. Buffers: 3 pictures + a 1 MB sound ring, allocated
  at start. The JPEG encoder's output buffer has the worst-case size for
  the picture (it never grows).
- The guest cannot slow itself or the host down through it: the vCPUs
  never wait for the recorder (a full queue drops pictures, a full
  sound ring drops sound); the grabber takes the device lock only inside
  `display_render()`, as the window does.
- Disk: under 512 MB free on the folder's drive, or on a write error,
  the recording stops by itself and its file is finished; AVI parts end
  at 1 GB.
- The sandbox is not weakened. Linux: the capture folder (made at start
  when `-control` is on) and `-record`'s folder are added to Landlock's
  rules before they are fixed; no exec (so no ffmpeg), no new syscalls
  (threads, files, the same calls the snapshot code uses). Windows: no
  policy changes; Media Foundation's DLLs are loaded from System32 with
  `LOAD_LIBRARY_SEARCH_SYSTEM32` when the first MP4 recording starts,
  after the mitigations apply (System32 images pass the image-load
  policy; hardware encoder MFTs, which are vendor DLLs, are not enabled).
  Not yet run on Windows: whether the H.264/AAC encoders work under "no
  dynamic code"; a failure while the encoders are set up (BeginWriting)
  falls back to AVI, a later one stops the recording with its reason.
Tests: `tests/test_record.sh` (also under TSan), `tests/test_record_linux.sh`.

**vslop-manager's Captures window** (`src/manager_capt_win.h`, 0.3)
lists, opens, renames and deletes the files in a VM's capture folder.
Attacker: whoever can write into that folder (the VM's process, which
saves there; any program running as the user). The folder itself is the
owner's (`capture-dir` in vm.cfg or the extra options, else the VM's
`screenshots`). The limits:
- Names: a file is listed only if `capt_name_ok()` (`src/manager_capt.h`)
  takes its name: valid UTF-8 (WC_ERR_INVALID_CHARS), at most 200 bytes,
  no C0/DEL/C1 controls, no bidirectional marks or overrides (a name that
  would read as another extension), no separators or `..`, no device
  name, and one of .png .jpg .jpeg .mp4 .avi. Every path is the folder
  plus such a name, built by the manager; names are shown in list cells
  and message boxes (no terminal, no format strings).
- Links: directories, reparse points and devices are not listed. Each
  action opens the file with `FILE_FLAG_OPEN_REPARSE_POINT` and checks it
  is a plain disk file. Rename renames that handle
  (`SetFileInformationByHandle(FileRenameInfo)`, never replacing); a
  thumbnail is decoded from that handle. Delete passes the path to
  `SHFileOperationW` (Recycle Bin, `FOF_WANTNUKEWARNING`) right after the
  check: a file swapped for a link in between is recycled as the link,
  never its target.
- Bounds: 10000 files listed, 100000 entries looked at; thumbnails only
  for files up to 64 MB and pictures up to 16384 pixels a side and 64
  megapixels, at most 200 kept. Pictures are decoded by Windows' WIC
  codecs in the manager's process (what Explorer does for the same
  folder); videos are never decoded.
- Open uses ShellExecute's "open" on that path: the program Windows has
  for the extension, which the listing limits to pictures and videos.
Tests: `tests/test_manager.sh` (the name rules with hostile names; the
`--selftest` under Wine: hostile and unlisted entries, a broken and an
oversized picture, rename refusals, a delete). Not run on Windows, so a
real symbolic link in the folder has not been tried (Wine cannot make
one).

## vslop-manager's update check and the release workflows (2026-12-19)

The update check (`src/manager_update.h`, logic in
`src/manager_update_core.h`) is the first code in VirtualSlop that
contacts a server on its own. The rules:
- **Off until the user says yes**, asked once at the first start; at most
  one automatic check a day (also when it failed), plus **Check now**.
- **Only api.github.com, over HTTPS** with WinHTTP's own certificate
  checks (no `SECURITY_FLAG_IGNORE_*`), TLS 1.2 or later, the system's
  proxy. The request: `GET /repos/c0nfund0/VirtualSlop/releases/latest`
  (or `/releases?per_page=20`), User-Agent `vslop-manager/VERSION`,
  GitHub's Accept and API version headers. Cookies off, automatic logon
  at the highest security level (no Windows credentials), no
  identifiers. GitHub sees the IP address and the version. Only the
  `--selftest` can point the check elsewhere (a fake server on
  127.0.0.1, plain HTTP).
- **The answer is untrusted** (a compromised account or proxy, a bug):
  read on a worker thread, at most 2 MB, then a strict JSON reader
  (RFC 8259 only: valid UTF-8, no lone surrogates, nesting at most 32, no
  trailing text) that keeps seven fields per release, each bounded; a
  wrong type or an over-long tag, link or date makes the release
  unusable. Release notes are shown as plain text in a read-only edit
  control, with control characters and bidirectional overrides removed.
  The release page link is opened only when it starts with
  `https://github.com/c0nfund0/VirtualSlop/releases/` and holds only
  `[A-Za-z0-9._~%/-]`; otherwise the fixed releases page is opened.
  Tests: `tests/test_update.sh`, fuzz target `update`, the manager's
  `--selftest` against the fake server.
- **Nothing is downloaded, installed or run.** A malicious answer can at
  worst show wrong text and offer a link into this repository's release
  pages.

The release workflows (docs/RELEASING.md): `release.yml` runs only for a
tag push or Run workflow, both of which need write access; it checks the
tag's name before using it, builds only commits on `bootstrap`, and
creates drafts that the owner publishes. `dev-build.yml` runs on
`workflow_run`, which has write access whoever caused the run it follows:
its gate accepts only completed, successful push runs on `bootstrap` of
this repository (not pull requests, not forks) for the commit that is
`bootstrap`'s tip. The builds (`release-build.yml`) run with a read-only
token and no secrets; only the publishing jobs get `contents: write`,
`id-token: write` and `attestations: write`. Actions are pinned by SHA.
Release files carry build provenance attestations and `SHA256SUMS`; they
are not Authenticode-signed (a hook exists for that).
## Host USB devices over USB/IP (-usbdev, 2026-12-19)

`src/dev/usb_pass.c` and `src/net/usbip.c` (docs/USB_PASSTHROUGH.md)
connect to a USB/IP server and pass a real USB device's traffic between
it and the guest. New untrusted input: the **server and the device**
(BadUSB, a hostile process on port 3240), besides the guest. The rules:
- The server's address comes from the owner (`-usbdev`, vm.cfg, the
  control port), never from the guest; 127.0.0.1 by default. The guest
  only sends URBs to devices the owner attached; it cannot open
  connections through this.
- Everything the server sends is checked before use: reply versions and
  codes, device count (<= 64) and interface count (<= 32), strings cut at
  their field and made printable, bus IDs checked; a RET_SUBMIT must name
  a URB that was sent, and its length may not exceed the URB's (else the
  connection is a protocol error and the device is unplugged); IN data
  is read into the receiver's own buffer and copied into the URB's
  buffer, whose length is known before the read, under the lock and only
  while that URB is still in flight (AUD-01). Linux error numbers are protocol constants, not the host's.
- The guest side: the xHCI copies at most a TD's own length, through
  `core/guest_mem.h`, only with bus mastering on. Budgets: 4 devices, 2
  threads and a socket each, 32 URBs per device, 16 TDs in flight, each
  at most 4 MB (64 MB in all, allocated per TD and freed at completion),
  TDs of at most 512 TRBs.
- Ownership: a transfer's buffer belongs to the device from submit until
  `done`; the sender writes from it with the lock released and marks it
  `sending` (a reply that arrives early is held until the send ends); the
  receiver never writes into it with the lock released (AUD-01: an early
  reply let the sender complete a URB while the receiver still read a
  second reply's data into it); only the last of the two threads
  completes what is left. While an attach imports, the slot is
  `PS_ATTACHING` and nothing else takes, detaches or cleans it (AUD-17).
- Descriptors are not parsed by vslop: they go to the guest's USB stack,
  which must cope with hostile devices as on hardware.
- Snapshots are refused while a device is attached.
- Sandbox: unchanged. Linux: `socket(AF_INET)`/`connect` were allowed
  already (the NAT), and Landlock's network rules cover binding only, so a
  "port 3240 only" rule is not possible next to the NAT. Windows: no
  policy restricts outgoing connections.
- Isochronous IN (2026-12-19, webcams): a stream keeps at most 8 ISO
  URBs in flight, each at most 32 packets and 128 KB; its packet queue is
  at most 2 MB (2048 packets); at most 2 streams per device and 8 of its
  32 table slots kept for other transfers. From the server: the total
  length at most packets x packet size and the packet count the one sent
  (else protocol error, disconnect); each packet at most its size and
  the lengths adding up to the total (else the URB's packets are dropped
  and counted; every byte the header announced is still read, so the
  stream stays in step). Data and descriptors are read into the
  receiver's own buffer and copied into the queue under the lock only
  while the URB's slot and the stream's generation are unchanged (the
  AUD-01/AUD-17 rule); a stop or restart by the guest changes the
  generation. From the guest: the packet size (at most 48 KB) and
  interval come from the endpoint context and are bounded; a packet
  goes into a TD only up to the TD's length (`core/guest_mem.h`); 256
  TDs per doorbell, the rest from the poll. A full queue drops and
  counts, it never waits or grows.
Tests: `tests/test_usb_pass.sh` (eight hostile-server cases, the reply
races step by step, hostile isochronous replies and their races under
ASan and TSan), `tests/test_usb_pass_linux.sh`,
`tests/test_usb_isoch_linux.sh`, fuzz target `usbip` (with an
isochronous stream).

## Host USB devices in vslop-manager (usb-device, usbipd state; 0.3)

vm.cfg's `usb-device = VID:PID[,serial=S][,server=...]` lines name a host
USB device by what it is; at each start vslop-manager and `vslop start
NAME` look up its current bus ID and pass `-usbdev`
(docs/USB_PASSTHROUGH.md "Manager"). New inputs and their attackers:
- **vm.cfg's usb-device and usbdev lines** (a file anyone could edit, as
  every vm.cfg line): VID and PID exactly 4 hex digits, a serial of 1-63
  printable ASCII characters without space `,` `=` `"` `\` `&`, a server
  of four numbers 0-255 or `localhost` with a port 1-65535 (5 digits at
  most), a bus ID as `usbip_busid_ok()`; at most 4 lines. A usb-device
  server must be loopback: its bus ID comes from this computer's list, so
  a line cannot point the lookup at another machine. A refused line stops
  the VM from loading, with its line number.
- **The output of `usbipd state`** (a local program's output; its strings
  come partly from the USB devices: the description, the serial inside the
  instance ID): read whole up to 256 KB (more is refused), parsed by a
  small JSON reader in `src/manager_usb.h` with a nesting limit of 16, no
  allocation, fixed buffers (longer strings cut at a character), at most
  64 devices; malformed JSON is refused as a whole. A device whose bus ID,
  VID, PID or serial is not well formed is left out; descriptions pass
  `mgr_usb_clean()` (C0, DEL, C1 and bidirectional overrides become `?`)
  before they are shown.
- **Running usbipd** (`src/usbipd_win.h`, vslop-manager and `vslop
  start NAME` on Windows): usbipd.exe from `%ProgramFiles%\usbipd-win\`,
  else from the absolute PATH entries in order - never the current folder
  or a relative entry (CWE-427), no shell, CreateProcessW with the full
  path; the child inherits only its stdout pipe and NUL (a handle list, or
  it is not started), has no window, must end within 10 s and may print at
  most 256 KB, else it is ended and nothing is used. On Linux `vslop start
  NAME` asks the USB/IP server on 127.0.0.1 for its device list instead
  (`usbip_devlist()`, the reply checked as in the section above) and reads
  a device's serial from `/sys/bus/usb/devices/BUSID/serial` (bus ID
  checked first, `O_NOFOLLOW`, at most 64 bytes, checked like vm.cfg's).
- **Which device is passed:** exactly one plugged-in, shared device not in
  use by another client may match an entry; none or several (identical
  devices without a serial) means the entry is left out with a note, never
  a guess. Two entries never get one device.
- **Elevation** (Settings > USB devices, "Share"): the only thing run as
  administrator is usbipd.exe, found as above, with the parameters `bind
  --busid ID`, ID a bus ID the parser checked (letters, digits, `-.:`);
  only after the user confirms a message that shows the command, and
  Windows' own consent prompt. vslop-manager itself never runs elevated.
- **The VM's answer to Attach now / Detach now** (the control pipe, the
  VM's own process): cleaned by `mgr_usb_clean()` before it is shown.
- The USB/IP server and the device itself stay covered by "Host USB devices
  over USB/IP" above.
- **Installing usbipd-win** (0.4: the USB page, the VM window, `vslop
  usb`): vslop never downloads or runs an installer. "Install usbipd-win"
  starts winget.exe (absolute PATH entries, then
  `%LOCALAPPDATA%\Microsoft\WindowsApps`; never the current folder) with
  the fixed arguments `install --exact --id dorssel.usbipd-win` in a
  console of its own, after the user confirms a message that shows the
  command; winget checks the package and Windows asks for elevation. The
  other way opens one fixed URL (the project's releases page).
- **The VM window's USB menu** (0.4, `src/vmwin_usb_win.h`; option B,
  owner 2026-12-20: **no helper process**): the sandboxed VM process never
  starts usbipd, winget or a browser - there is no `vslop.exe -usb-helper`.
  Devices > USB devices attaches and detaches devices that are already
  shared, by bus ID: the ID is checked (`mgr_usb_busid_ok()`) before it
  reaches the machine's `usb_plug`, and the VM's answer is cleaned
  (`mgr_usb_clean()`) before it is shown, in the title note and in the
  message box. For anything else - sharing a device, installing usbipd-win -
  the menu only prints the manual steps. Those two actions are done from
  vslop-manager (Settings > USB devices; the manager is not sandboxed, see
  the bullet above) or by hand as administrator (`usbipd bind --busid
  BUSID`, winget, the releases page). Attacker: a guest that has taken over
  the VM process - what it gains from the menu is a control-port
  `usb attach/detach BUSID` with a checked bus ID and a cleaned reply, plus
  fixed or cleaned text; it cannot make the process start anything.
- **`vslop usb NAME attach|detach DEV`**: DEV must pass
  `mgr_usb_busid_ok()` before it reaches the control pipe's command; the
  VM's answer is cleaned before it is printed.
Tests: `tests/test_manager.sh` (the vm.cfg lines with 38 hostile forms;
the usbipd output: real-looking, 25 malformed forms, nesting, size and
count limits, 20000 random corruptions; the lookup's refusals; under
Wine with a stand-in usbipd.exe: a hanging, a 300 KB, a failing and a
garbage answer each refused, usbipd.exe in the current folder and on
relative PATH entries not used; the page's bind ran with exactly those
parameters; an escape in the VM's answer not shown), `tests/test_vmlib.sh` (Linux: a
usb-device line found in `tests/usbip_fake.py`'s list and imported; Wine:
the stand-in found on PATH; `vslop usb` refusing a bad DEV, the answer
cleaned, an unshared device refused with the manual share steps and
`--share` refused with the pointer to the manager), `tests/test_vmwin.sh`
(the USB menu under Wine: the fixed items; attach/detach through the
stubbed usb_plug with a checked bus ID; a bad bus ID refused before any
work; a failed attach shown cleaned with the share steps; the instructions
box with the manager/bind/winget/page steps; the busy and no-USB-controller
states), fuzz target `usbipd`.

## VM operations: vslop set, clone, save state, disk resize (0.4, 2026-12-20)

Commands that change a powered-off VM of the library (docs/USAGE.md "vslop
commands"). They run in the vslop process before any VM is made (no
sandbox needed: no guest, no peer). New inputs and their attackers:
- **`vslop set NAME KEY=VALUE`**: the words are the owner's (trusted); the
  VM's vm.cfg it starts from is untrusted as always (read with
  `mgr_vm_parse()`, bounded). Each value is bounded and checked twice: by
  the manager's Settings checks (`mgr_set_key()`, the same limits as the
  dialog) and by vslop's own option table (`opts_check_words()`: what a
  start would refuse is refused now); text values must pass
  `mgr_value_ok()` (one line, valid UTF-8, no control characters), so a
  value cannot add a line to vm.cfg. The result is written as the manager
  writes it, read back with the manager's parser, and only then written
  through `host_save_file()` (one helper: a new file, links not
  followed, renamed over vm.cfg). One refusal writes nothing. Values from
  vm.cfg shown by `--list` and vslop's messages quoting a value go
  through `term_filter()`. A running VM is refused (it holds what it read
  at start; the manager may write the file too).
- **`vslop clone NAME NEWNAME`**: NEWNAME is the owner's, checked as the
  manager checks a VM name (no separators, no reserved device names), so
  the new folder is one level inside the library. The source's vm.cfg,
  snapshots.cfg and VDI headers are untrusted files, read as at a VM start
  (the same parsers; snapshots.cfg's images confined to the VM folder or
  vm.cfg's own disks, AUD-02/03); the copies are written only into the
  temporary folder, by names vmlib.c makes from the last part of each path
  (never a folder part, never a dot first, never vm.cfg/manager.cfg/
  snapshots.cfg). The VDI copy is a new file vslop writes from what it
  read through the checked chain reader, not a copy of the source's
  header or map. Small files (fda, bios-vars, manager.cfg) are read only
  up to 64 MB. The temporary folder's leftover is emptied of plain files
  only. A failure removes what was written; the source is only read.
- **Linked clones** (`vslop clone --linked SNAPSHOT`):
  `linked-clones.cfg` in a VM folder is an untrusted file (a VM folder
  may come from anywhere): read only up to 64 KB and 64 records, each
  `clone = ID,NAME` with NAME a bare folder name (no separator, no `:`,
  not starting with a dot, no control characters), resolved only as the
  folder next to this VM's and only tested for a vm.cfg there - nothing
  in it is opened, written or deleted. A file that does not read refuses
  every snapshot delete and restore of the VM (fail closed: a clone's
  base is never merged away because its record was damaged). The worst a
  hostile file can do is keep the owner from deleting a snapshot, which
  removing the file undoes. The clone's own snapshots.cfg names images
  outside its folder only as its vm.cfg's disks (AUD-02's rule: the base
  image is a vm.cfg disk; the differencing images are its own
  `Snapshots/{UUID}.vdi`), and the snapshot marked `linked = 1` is never
  deleted or merged into, so a clone never writes the source's files.
  vslop-manager's Delete... reads the same file with the same parser
  (`src/disk/linked_clones.h`) and refuses to delete a VM with a live
  linked clone, or whose file does not read.
  The record is written through host_save_file() before the clone's
  folder appears: an interrupted clone leaves a stale record (ignored),
  never a clone without one.
- **vslop-manager's VM operations** (right-click menu, Clone...,
  Size...): each runs vslop.exe with arguments the user typed (a name,
  a size), so the checks are vslop's; its output is only shown, and a
  progress line is read only for a number 0-100. Cancel of a clone
  deletes the plain files of the library's `.NAME.clone` folder (its
  path made from the library and the typed name, not read from a file;
  folders and links in it are left alone) and then the folder if empty.
  The size dialog reads a disk image's first 0x180 bytes for the size it
  shows (a file the user chose; shown, not used).
- **Save state** (`savestate`, the resume at start): the control port's
  command is one more machine command for an authenticated client (as
  `snapshot take` and `poweroff`). The resume reads files in the VM
  folder (untrusted): the name `resume-ID-{UUID}.state` is parsed
  strictly (digits, the state file's UUID form, `dsnap_state_ok()`'s
  confinement), at most one is taken, and the file goes through the
  snapshot loader as any live restore does (checked whole, DSN0 link
  required to match the ID and UUID of its name). It is deleted before
  the guest runs - refused (crashed state) if it cannot be - so a state is
  never loaded twice onto disks that changed since.
- **`vslop -resize IMAGE SIZE`**: the image is a file the user opens (its
  header is the attacker's): vdi_header() checks it (SEC-012 limits:
  block count, block size, offsets inside the file), every block map
  entry is checked against the allocated count before it is used as a
  slot number, SIZE is bounded (whole MB, at most 16 TB, parsed without
  overflow), the new block count at most VDI_MAX_BLOCKS and the new data
  offset within the header's 32 bits. VDIs in the Snapshots folder next
  to it are opened read-only and only their header is read.

## 3D GPU (-gpu3d, OpenGL; 0.4.3, 2026-12-22)

Off by default. With `-gpu3d on` and a build with virglrenderer (the
release vslop.exe), the guest's virtio-gpu 3D commands run on the host's
OpenGL: Mesa's virgl driver in the guest sends a gallium command stream,
virglrenderer 1.3.0 (MIT, pinned in tools/third_party.lock) translates it
to OpenGL calls on a context vslop makes (WGL on Windows, surfaceless EGL
on Linux), on one thread of its own (src/host/host_gpu3d.c). Every context
is a core-profile one in a single share group (a guest's contexts use one
another's resources, as on QEMU); the renderer's own context 0 is made
current before each command. With 3D on, the screen's 2D resources
(RESOURCE_CREATE_2D) are made in the renderer too, as render targets,
because Xorg's glamor draws on them with GL; their backing is attached as
for a 3D resource (below), and the cursor's image is read back from the
renderer through a bounded buffer.

What this exposes, and what holds it:
- **The renderer parses guest data.** The command stream is a guest-made
  program for virglrenderer's decoder and, through it, the host GPU
  driver's shader compiler. A bug in either is reachable from the guest.
  The device bounds what reaches them (dev_virtio_gpu.h "Security"): at
  most VGPU_SUBMIT_MAX bytes per submit, whole words, copied once; ids
  looked up, boxes and levels checked in 64-bit; 3D resources capped by
  VGPU_MEM3D_BUDGET; a context must exist for its commands.
- **The backing is guest RAM, in place.** A 3D resource's backing is handed
  to the renderer as host pointers into guest RAM, each range checked with
  gpa_ptr() at attach. This is the one exception to "copy guest memory
  once" (AGENTS.md rule 2): Mesa's uploads (COPY_TRANSFER3D in the stream)
  read the backing directly. The renderer bounds every access by the
  ranges it holds and treats the bytes as pixels or vertices only, so a
  guest changing them concurrently changes only its own picture. Guest RAM
  is one allocation that is never moved or decommitted while vslop runs;
  the pointers are dropped on DETACH_BACKING, UNREF, a device reset and a
  snapshot load, before the guest can reuse the memory.
- **The sandbox is lite.** GPU drivers make executable memory (shader
  compilers) and, on Linux, use their own ioctls and files, which the
  sandbox forbids. With -gpu3d on, Windows keeps everything except the
  "no dynamic code" mitigation; Linux keeps "no new privileges" only
  (Landlock and seccomp off, as with the SDL window). The status line says
  so.
- **`-profile secure` refuses `-gpu3d`**, and a snapshot is refused while
  any 3D context or 3D resource exists (the host GPU's state is not
  saved). A 2D resource made in the renderer is saved as a 2D one: its
  pixels read back into vslop's buffer, size-checked, and on load made
  again and uploaded from the attached backing.
- **Diagnostics change nothing by default.** `VSLOP_GPU3D_DEBUG=1` (debug
  contexts, the driver's messages printed - each distinct one once, at
  most 100) and `VSLOP_GPU3D_SHADERS=FILE` (the guest's shader sources
  appended to FILE, each distinct one once, up to 64 MB) are read from
  the environment at start by the person running vslop; the guest cannot
  turn them on. FILE gets guest-chosen text: it is for reading, not for
  running.

Fail closed: without the library, with no OpenGL 3.3 context on the host,
or with -gpu3d off, the device offers no capset and refuses every 3D
command. The 0.4.0-0.4.2 design (Venus, Vulkan) never started: it passed
no callbacks to virgl_renderer_init(), which 1.3.0 refuses, and Venus in
1.3.0 runs only in its separate render server.

## HCS guest state and the module signing key (-engine hcs, 0.7.0, 2026-12-30)

For an HCS VM with Secure Boot and the GPU partition, vslop puts a
per-VM module signing key's certificate into shim's MokList in the VM's
guest state file (<disk>.vmgs), so the guest's DKMS-built dxgkrnl loads
without a MokManager round (docs/HCS_ENGINE.md "Guest state and the module
signing key").
- **The guest state file is untrusted input** (the guest wrote its
  variables): src/disk/vmgs.c bounds every offset and size, checks the
  CRCs and parses the JSON strictly; it writes only while the VM is off
  (opened for writing, which fails under a running worker), in the format's
  own crash-safe order, keeping the first original as <file>.before-mok.
  An encrypted state (a vTPM) is refused, never written.
- **The key widens what the guest trusts only for that VM:** one key per
  VM, trusted by that VM's MokList alone. The "file" provider keeps the
  private key in the VM's folder, DPAPI-encrypted for the Windows user and
  private to them, and hands it to the guest tools for DKMS signing:
  root in that guest can then sign modules for that guest, no more. The
  TPM provider (research/hcs-tpm) keeps the key in the host's TPM and
  signs digests instead (core/sign_key.h).

### The HCS engine: rights, channels, the vTPM (0.7.0, 2026-12-30)

- **Administrator rights for the GPU partition, and until the user joins
  "Hyper-V Administrators".** `-engine hcs` without `-gpu partition` runs
  as a member of that group (vslop says once which command adds the user;
  it never changes groups). vslop-manager stays a normal process: a VM with
  `gpu = partition`, or any HCS VM while the user's token is not in the
  group (owner, 2026-12-30, after an explanation of how to join it once),
  is started through one elevation prompt (ShellExecuteEx "runas"),
  declined means not started, nothing retries. The group itself gives
  control over every Hyper-V VM on the PC; an elevation gives everything
  for that one run.
- **An elevated vslop drops its privileges before the guest can reach
  it.** An escape from the VM itself lands in Hyper-V's VM worker
  (vmwp.exe), not in vslop; vslop's own guest-facing code (the Hyper-V
  socket services below, the window) is what an elevated vslop exposes.
  Once the VM has started, and before any of those takes data, it
  removes every privilege but SeChangeNotify for good
  (SE_PRIVILEGE_REMOVED); a failure is logged once and the VM runs on.
  Still left: the Administrators group (it cannot be taken out of a
  running process) and High integrity (Medium is untried with HCS). The
  full fix, an elevated HCS broker and an unelevated vslop for everything
  guest-facing, is planned after 0.7.0. The elevated vslop.exe writes its own
  console.log (`-console-log`) because handles do not pass an elevation.
  The manager stops it through the VM's control pipe, whose access list is
  SYSTEM, Administrators and the user (`D:P`, no other account, no remote
  clients) and which still needs the VM's control token; the manager never
  holds a handle with more rights than its own token.
- **The network is Hyper-V's Default Switch (0.7.0).** A VM with a
  network card gets one synthetic adapter on the Default Switch, through
  an HCN endpoint vslop makes before the start and deletes after it (and
  at the next start, by its per-VM name, after a crash). The exposure is
  that of any Hyper-V VM on the Default Switch: Windows' NAT gives the
  guest the internet and the LAN, and the guest can reach the host's
  services listening on the switch's vEthernet interface (unlike vslop's
  own NAT, where host access is off by default, SEC-011). A restriction
  is never dropped silently: a first card with `restrict=`, `nohost`, an
  internal network, a bridge, `dns=sinkhole:` or `dns-hosts=`, or any card
  under `-profile secure`, gets no adapter under HCS (fail closed: the VM
  starts without a network and console.log says why); only port
  forwards, capture, rates and further cards are ignored with a note. vslop opens no inbound
  port and sets up no port forward; it carries none of the packets. The
  adapter's MAC never is the host's (Hyper-V's prefix, random once per
  VM, or the card's own `mac=`). HCN's JSON answers are read with bounded
  parsers (`hcs_json_str()`, `hcs_json_ids()`, `hcs_json_prefix4()`,
  tested on hostile text).
- **vslop's own network when there is no Default Switch (0.7.0).** On a
  host with only the Virtual Machine Platform, vslop makes one ICS
  network named "VirtualSlop" (fixed id, non-persistent, shared by the HCS
  VMs, deleted by the last one; docs/HCS_ENGINE.md). It is made only for
  a card that is not blocked above, so the fail-closed rule holds. vslop
  adds no firewall rule, port forward or driver; HNS makes the switch and
  its host vEthernet adapter ("vEthernet (VirtualSlop)"), as it does for
  WSL. What the guest can reach: the internet and the LAN through
  Windows' NAT; on this computer, HNS's DHCP server (the network's
  EnableDhcpServer flag) and the ICS gateway's DNS proxy, and
  any service listening on all interfaces or on that adapter, as far as
  Windows Firewall lets it (Windows normally files such an adapter under
  the Public profile; unconfirmed on the owner's PC), like a guest on the
  Default Switch. vslop only ever creates or deletes its own id; other
  networks (the Default Switch, WSL's, Docker's) are only read, for the
  subnet clash check. A network with vslop's id but another name is not
  used or deleted. The lock is a named mutex (`Global\VirtualSlop-HCN`);
  another local program holding it only delays (30 s) or stops the
  network, said, never the VM.
- **The guest is untrusted on its Hyper-V sockets.** The listeners are
  bound to the VM's own id and take one connection at a time (the agent's
  and the signing service's at most four new ones a second). Port 50126, the guest agent: the same bounded parsers and
  limits as the virtio-serial agent (`src/ctl/agent.c`, fuzz target
  `agent`; `AGP_BODY_MAX`, `AGENT_FILE_MAX`, names cleaned, never
  replacing a file). Port 50125, the fast view: every message is checked
  by `src/core/fastview.c` (sizes, rectangles inside the frame, cursor
  shapes bounded) before anything is drawn; fuzz target `fastview`.
  Port 50127, the module signing service (Linux guests with Secure Boot
  only): requests of at most 64 bytes, exactly the two forms
  `src/ctl/sign_svc.c` knows (a SHA-256 digest to sign, the certificate),
  16 per connection, a 10 s receive timeout; anything else closes the
  connection (`tests/test_sign_svc.sh` sends hostile ones).
  Port 50128, a Windows guest's sound and microphone: every length and
  format is checked by `src/core/fastaudio.c` before a body is read, the
  buffer has a fixed size (a guest that sends too much loses its oldest
  sound); a refusal ends the connection; fuzz target `fastaudio`. The
  host's microphone is off by default and open only while the owner's
  switch is on and the guest says that a program records: the switch is
  the protection, not the guest's word. The guest tools install a
  third-party kernel driver in the guest (App Sandbox Virtual Audio,
  pinned by hash, its catalog's signature checked); none on the host.
- **Files dropped on the VM's window, and the window brought forward
  (0.7.0).** A drop's paths are given by another program (Explorer or
  whatever drags), so they are untrusted input: each goes through
  `agent_send_path()` with the same limits and `-agent-files` setting as
  Devices > Send files, folders refused. An elevated vslop (the GPU
  partition, or a user not yet in Hyper-V Administrators) takes no drops
  at all: Windows blocks drops from programs with less rights and vslop
  does not open its message filter (`ChangeWindowMessageFilterEx`) for
  them, since an elevated vslop could read, and send into the guest,
  files the dragging program cannot. Send files stays: the user picks
  the files in vslop's own dialog, which a lower program cannot drive.
  The manager's Screen button asks the control pipe's `window` (no
  arguments, this user's pipe only) and hands the foreground to that
  vslop's process id only (`AllowSetForegroundWindow(pid)`).
- **The bundled Virtual Display Driver** (the fast view's virtual monitor,
  in the guest tools) is third-party code under MIT, signed through the
  SignPath Foundation, pinned by SHA-256 in tools/guest-tools.lock with its
  licence; the guest installer checks the signature before installing it.
  It runs in the guest only; the host never loads it.
- **MokList is written only while the VM is off:** the guest state file is
  opened for writing, which fails while a VM worker holds it, so a running
  guest never sees its variables change underneath it.
- **The virtual TPM.** Hyper-V keeps the vTPM's state unencrypted inside
  the guest state file (.vmgs) when the VM runs through HCS (there is no
  key protector for HCS VMs). Whoever can read that file can recover what
  the guest sealed to its TPM (BitLocker keys, Windows Hello, LUKS). vslop
  makes the .vmgs and .vmrs private before every start (SYSTEM,
  Administrators and the user; the VM's own grant is added for the run and
  removed after it), and refuses to start a VM with a vTPM when that fails.
  On a volume without access lists (FAT, exFAT) the file is kept sealed
  instead (AES-256-GCM, the key wrapped by a non-exportable RSA key in the
  host's TPM, DPAPI without a TPM; every length of the sealed file bounded,
  its header authenticated, the plaintext's SHA-256 checked); while the VM
  runs, the plain file lives in an owner-only folder under
  %LOCALAPPDATA%.
  An administrator on the host can still read the files; the vTPM protects
  the guest's secrets from other users, not from the host's owner. The vTPM
  is on for Windows guests and opt-in for Linux (`-tpm on`); `-tpm none`
  turns it off.
- **The module signing key** (one per VM, its certificate in that VM's
  MokList only) never goes to the guest. The "tpm" provider makes it in the
  host's TPM (not exportable, this Windows user's key): its private part
  cannot be copied off the host, though anything running as the user can
  use it while the TPM is there. The "file" provider (a VM that already
  has one, or a host without a TPM) keeps it on disk, DPAPI-encrypted for
  the user: anything running as the user can copy it. With either, any
  process in that guest can obtain signatures for any module through port
  50127; only root there loads modules, and only that VM's MokList trusts
  the key, so this gives no guest process more than root in that guest
  already has.

## VHD images on the native engine (0.7.0, 2026-12-30)

vslop's own engine reads and writes `.vhd` disks in place
(src/disk/disk_vhd.c), so one file serves both engines.
- **The image is untrusted input** (a file the user opens, possibly made
  elsewhere): the footer's and the dynamic header's checksums are
  verified; the size is whole sectors of at most 2040 GB, the block size a
  power of two from 64 KB to 32 MB (a new block is one buffer of that
  size, the guest's only allocation here), the table at most 4M entries; every
  offset is checked against the file's size; every stored block must lie
  inside the file, clear of the headers, the table and every other block,
  all before the guest's first request. Differencing VHDs, VHDX and a VHD
  marked as part of a saved Hyper-V state are refused. A fixed VHD's
  guest sees exactly its current size: no guest write reaches the footer.
- **Crash safety:** a new block is stored at the end in an order that
  keeps the footer whole and the table pointing only at written data
  (disk_vhd.h); without a flush between the steps, as for VDI.
- **One engine at a time:** the file lock host_open() takes (Windows'
  share mode, Linux's flock) keeps the native engine and an HCS VM (whose
  worker holds the VHD) from opening it together.
- Tests: tests/test_vhd.sh (malformed headers, 20000 damaged images,
  crash points, qemu-img round trips), fuzz target `vhd`.

## VHDX images on the native engine (0.7.0, 2026-12-30)

vslop's own engine reads and writes `.vhdx` disks in place
(src/disk/disk_vhdx.c, its host glue disk_vhdx_host.c), so one file
serves both engines and a Hyper-V VM's disk opens as it is.
- **The image is untrusted input** (a file the user opens, possibly made
  elsewhere): headers and region tables are used only with a valid
  CRC-32C; the log at most 32 MB, the BAT at most 2^24 entries (128 MB of
  table), the disk at most 64 TB, region and metadata tables at most 2047
  entries, blocks 1-256 MB a power of two; every region, metadata item
  and stored block lies inside the file and clear of the headers, the log,
  the BAT and the metadata, all checked before the guest's first request.
  An unknown required region or metadata item and 4096-byte logical
  sectors are refused; a differencing VHDX: "VHD and VHDX chains" below.
- **Log replay** writes into the file only what a fully checked sequence
  says (every entry's CRC-32C, log GUID, consecutive sequence numbers from
  the head's tail, every data sector's sequence number), never into the
  first 192 KB or the log itself, with zero runs bounded to 4 GB per
  replay and at most 16 heads tried, so a hostile log costs bounded work
  and changes nothing outside the file's own structures and data. A file
  with a log to replay opened read-only gets the same checked replay held
  in memory (bounded by the log's 32 MB), the file unchanged.
- **Crash safety:** a new block's data is flushed before its BAT entry,
  which goes through the log (entry, flush, page in place, flush, entry
  wiped, flush): a crash or power failure leaves a file whose BAT points
  only at written data, or a log the next open replays.
- **One engine at a time:** the same host_open() lock as a VHD's.
- Tests: tests/test_vhdx.sh (36 hostile files, 12 hostile logs, a crash
  at every step with unflushed and torn writes, qemu-img both ways),
  tests/test_vhdx_linux.sh, fuzz target `vhdx`.

## VHD and VHDX chains: differencing disks, snapshots, linked clones (0.7.0, 2026-12-30)

A differencing VHD or VHDX names its parent by path (src/disk/disk_chain.c,
the locators parsed by disk_vhd.c and disk_vhdx.c). The attacker is the
file: a VHD or VHDX from anywhere, whose locators can name any path.
- **Locator parsing is bounded**: a VHDX locator item at most 64 KB with
  at most 64 keys, each key once, offsets and lengths inside the item;
  VHD locators at most 8, each kind once, inside the file; paths at most
  1024 UTF-16 units, refused with an unpaired surrogate, NUL or any C0,
  DEL or C1 control character, so no locator text can drive the
  terminal. Fuzz targets `vhdx` (flag 16) and `vhd` cover both parsers.
- **Confinement**: only the relative locator (or the absolute one's last
  part as a name in the child's folder) is followed; absolute paths,
  drives, `:` (streams, device paths), UNC paths, DOS device names,
  wildcards and names ending in a dot or space are refused; `..` stops at
  the VM folder (the child's folder, or its parent for `Snapshots/`);
  outside it only a disk vm.cfg names, exactly. The parent's real path
  (`dsnap_host->canon`: realpath, GetFinalPathNameByHandle) must equal the
  folder's real path plus the parts, so a symlink, junction or other
  reparse point inside the folder is refused. Error messages name the
  resolved path, never echo locator text.
- **Identity before data**: each parent is opened read-only and must have
  the child's format and size and the identity the child recorded (a
  VHD's unique id, a VHDX's DataWriteGuid) before any of its data is
  read; at most 60 files; a loop (the same host file id twice) is
  refused. Parents are never written; a snapshot's frozen image opened for
  writing is opened read-only (the start then refuses it).
- **Crash safety**: new blocks are written whole (data flushed before the
  BAT entry; VHDX BAT pages through the log), merges write through the
  parent's own crash-safe path with the child shadowing each block until
  the commit, and a relink switches one sector (VHD: two header slots) or
  one log entry (VHDX). tests/test_disk_chain.sh and test_disk_snap.sh
  crash every file change of these.
- **Deletion** (snapshot delete, repair) removes only a file named
  `Snapshots/{UUID}.vhd` or `.vhdx` in the VM folder that is a differencing
  image of that identity, as for `.vdi`.
- **HCS**: the VM is given access to each parent the same checks found
  (hcs_win.c `hcs_chain_access()`), and loses it at the end and on every
  failure path.
- **Not covered**: a local process that swaps a link into the VM folder
  between the check and the open (the folder is the user's own; outside
  the threat model); on Windows the checks have not run yet.

## Third-party dependencies: libtpms and OpenSSL (2026-12-18)

The TPM runs guest-supplied commands through libtpms, and libtpms reads
the `-tpm` state file (host-owned, but restored on every start): its bugs
are vslop's attack surface. Versions are pinned with SHA-256 in
`tools/third_party.lock`, used by `tools/build_mingw_tpm.sh` (Windows) and
`tools/fetch_libtpms.sh` (Linux); a mismatching download is refused.

- **libtpms 0.10.3** on both platforms (was 0.9.6 on Windows, Ubuntu
  22.04's 0.9.3-0ubuntu1.22.04.2 on Linux). Fixes CVE-2025-49133
  (HMAC signing, out-of-bounds access / abort; fixed upstream in 0.10.1 /
  0.9.7 - Ubuntu's package had it backported, the Windows build did not),
  CVE-2026-21444 (0.10.x only), and the 2026-12 advisories: CVE-2026-85769,
  GHSA-3j28-cv9j-8gmr (out-of-bounds reads when unmarshalling TPM 2 state),
  GHSA-m5jc-r52r-v223, and TPM 1.2 ones vslop does not build
  (`--without-tpm1`). Ubuntu's package had none of the 2026-12 fixes when
  checked, which is why the Linux build now uses upstream too. The tarball
  is GitHub's archive of tag v0.10.3; its hash was checked against the
  maintainer's GPG signature on the release page.
- **OpenSSL 3.5.10** (LTS until 2030-04) in the Windows build; 3.0, which
  the build used before (3.0.15), went out of support in 2026-09. The Linux
  build links the distribution's libcrypto, updated by the distribution.
- **TRE 0.9.0** (POSIX regex, Windows build only): libtpms 0.10 matches
  TPM profiles (JSON, also stored in the state file) with regular
  expressions MinGW lacks. Fixed patterns; the subject is the profile text.
- The Windows build of libtpms used its own crypto code instead of
  OpenSSL's functions until now (configure's link checks failed against a
  static libcrypto without Windows' system libraries); it now uses
  OpenSSL's, as on Linux. State files are compatible both ways (checked
  with a persistent key and the owner seed, old and new builds, both
  platforms).
- Watching for new advisories: github.com/stefanberger/libtpms/security
  and openssl-library.org/news/vulnerabilities; the lock file's header says
  how to update.

## Findings

### SEC-001 - INT 13h extended read/write: 64-bit buffer address wraps the RAM check (host memory read and write)

- **Severity:** Critical. **Component:** built-in BIOS, `src/core/vslop_core.h`.
- **Location:** `src/core/vslop_core.h:130` (`chk()`), `src/core/vslop_core.h:1473-1477` (INT 13h AH=42h/43h).
- **Description:** the Enhanced Disk Drive packet may carry a 64-bit flat
  buffer address (segment:offset FFFF:FFFF, packet size >= 18h). The address
  is checked with `chk(a, cnt * ssz)`, which is `a + n <= ram_size` with no
  overflow check, so an address such as `2^64 - 16` passes (`a + n` wraps to
  a small number). `disk_rw(d, lba, cnt, ram + a, ...)` then reads disk
  sectors to, or writes them from, `ram - 16`, i.e. host memory just before
  guest RAM. The offset is any 64-bit value, so the target is anywhere in the
  host process's address space relative to the guest RAM mapping, and the
  length is up to 65535 sectors.
- **Guest trigger:** any real-mode code calls INT 13h AH=42h (read) or 43h
  (write) with such a packet; DOS programs and boot sectors can do so
  directly. Guests that do not use the built-in BIOS (UEFI with `-bios`,
  `-kernel`) can still reach it: the BIOS trap is any `OUT 0E0h, AL` executed
  with a code segment base of F0000h and RIP between 100h and 900h
  (`src/vslop_kvm.c:689-703`, `src/vslop.c:639-648`), which a guest kernel can
  set up with its own GDT and page tables. Disk data is guest-controlled (the
  guest writes the sector first through the normal path).
- **Impact:** AH=42h writes guest-chosen bytes at a guest-chosen offset from
  the RAM mapping (write-what-where); AH=43h copies host memory onto the
  virtual disk, from where the guest reads it back (information leak, which
  defeats ASLR). Together: code execution in the vslop process, i.e. a full
  VM escape with the user's privileges.
- **Evidence:** confirmed by running. `tests/fuzz/repro/bios-int13-flat-wrap`
  gives "AddressSanitizer: heap-buffer-overflow ... WRITE of size 512 ... 16
  bytes to the left of" the guest RAM buffer, from `disk_rw` <- `int13`
  `vslop_core.h:1477`; `...-wrap-write` gives the matching READ of size 512
  (UBSan first notes "addition of unsigned offset ... overflowed" on line
  1477).
- **Status: fixed** (2026-12-16). `chk()` is now `a <= ram_size && n <= ram_size - a`, so no
  sum can wrap; both reproducers run clean (and fail on the code before the fix).
  The BIOS trap is still reachable from any guest (see below), which now
  only reaches correctly checked code.
- **Fix direction:** make `chk()` overflow-safe (`a <= ram_size && n <=
  ram_size - a`), and since the whole BIOS assumes RAM below 1 MB for real
  mode buffers, refuse flat addresses that do not fit in RAM at all. Accept
  the BIOS trap only when the built-in BIOS is the firmware (not with `-bios`
  or `-kernel`) and the vCPU is in real or virtual-8086 mode.

### SEC-002 - fw_cfg DMA: guest-physical address wraps the RAM check (host memory write)

- **Severity:** Critical. **Component:** fw_cfg, `src/dev/dev_fwcfg.c`.
- **Location:** `src/dev/dev_fwcfg.c:82-87` (`fwcfg_gpa()`), used at lines 91, 99-101 and 108.
- **Description:** `fwcfg_gpa(a, n)` returns `ram + a` when `a + n <=
  ram_size`, again without an overflow check (the copies of the same helper
  in `dev_ahci.h:67`, `dev_xhci.h:90` and `dev_e1000e.h:97` do check). The
  DMA descriptor address (ports 514h/518h) and the transfer address inside
  the descriptor are both 64-bit guest values. With a descriptor at
  `2^64 - 8`, vslop reads the descriptor from, and writes the 4-byte status
  to, host memory before guest RAM. With a transfer address of `2^64 - X`
  and a read control, the selected item's bytes (and zeros past its end) are
  written to `ram - X`, for up to 4 GB.
- **Guest trigger:** with `-bios` (UEFI, the configuration used for Ubuntu
  and the Windows 11 path), any guest kernel writes the descriptor's address
  to I/O ports 514h/518h. No PCI or bus mastering setup is needed.
- **Impact:** host memory write at a guest-chosen offset. The data comes from
  fw_cfg items (ACPI tables, the file directory, `etc/` files, kernel image
  with `-kernel`) and zeros; with the "skip" control bit the guest positions
  `fw_off` byte by byte, so it can pick any byte value that occurs in any
  item and write it one byte at a time: effectively arbitrary content. VM
  escape, as SEC-001.
- **Evidence:** confirmed by running. `tests/fuzz/repro/fwcfg-dma-wrap`:
  "heap-buffer-overflow ... WRITE of size 1 ... 16 bytes to the left of" the
  RAM buffer in `fwcfg_dma` `dev_fwcfg.h:101`;
  `tests/fuzz/repro/fwcfg-dma-desc-wrap`: READ 5 bytes to the left, in
  `be32get` <- `fwcfg_dma` `dev_fwcfg.h:93`.
- **Status: fixed** (2026-12-16). `fwcfg_gpa()` checks `a <= ram_size && n <= ram_size - a`
  and the same for high RAM; the three reproducers run clean (and fail on the
  code before the fix). The shared helper now exists: `src/core/guest_mem.h`
  (see "Patterns").
- **Fix direction:** one shared, overflow-safe guest-physical-to-host helper
  for every device (see "Patterns"), and use it here.

### SEC-003 - IDE: NULL pointer dereference when the selected device is switched to an empty position mid-command

- **Severity:** Medium. **Component:** IDE controller, `src/dev/dev_ata.c`.
- **Location:** `src/dev/dev_ata.c:308` (`atapi_packet`: `d->disk->nsec`),
  `:438` (`ata_buffer_done` X_OUT -> `disk_rw(d->disk ...)`, which reads
  `d->present` at `src/core/vslop_core.h:1410`), `:460-463` (`bm_run`: `dk =
  d->disk; ... dk->ssz`), and `ata_in_block`/`atapi_chunk` the same way.
- **Description:** a command is started on the device that exists (master),
  then the guest writes the drive/head register (`reg 6`, bit 4) to select
  the empty slave position. `ata_out` changes `c->sel` at once
  (`dev_ata.h:617`), but the transfer state (`c->xfer`, `c->dma`) stays.
  The next data-port write (`dev_ata.h:598-602`) or bus-master start
  (`:536`) completes the command on `ata_cur(c)`, the slave, whose `disk` is
  NULL. `ata_in` guards this case (`:563`), `ata_out`'s data path and
  `bm_run` do not.
- **Guest trigger:** a few port writes, ring 0 (or any program under DOS),
  whenever a disk or CD is on the IDE controller (the built-in BIOS default;
  with `-bios` the disks are on AHCI and the IDE channels are empty, so
  nothing can be started there).
- **Impact:** the vslop process crashes (reads at address 0x10 and similar):
  host-side denial of service; not exploitable beyond that on systems that
  do not map page 0.
- **Evidence:** confirmed by running: `tests/fuzz/repro/ide-pio-write-empty-slave`
  (SEGV in `disk_rw` <- `ata_buffer_done`), `tests/fuzz/repro/ide-dma-empty-slave`
  (`bm_run` `dev_ata.h:463`); the fuzzer found the ATAPI variant
  (`atapi_packet` `dev_ata.h:308`) by itself within a minute, and many
  duplicates (see "Fuzzing").
- **Status: fixed** (2026-12-16). Selecting the other device drops the command in progress
  (`ata_out`), and `ata_buffer_done` and `bm_run` also refuse a position with
  no disk; the three reproducers run clean (and fail on the code before the fix).
- **Fix direction:** check `d->disk` at the top of every path that completes
  a command (`ata_buffer_done`, `bm_run`, `atapi_packet`), or abort the
  transfer when the selection changes, as a real drive would (the command
  belongs to the device that accepted it).

### SEC-004 - xHCI: endless loop on an OUT endpoint ring that links back to itself

- **Severity:** Medium. **Component:** xHCI, `src/dev/dev_xhci.c`.
- **Location:** `src/dev/dev_xhci.c:600-607` (`xhci_doorbell`, OUT endpoints).
- **Description:** for an OUT endpoint, the doorbell handler drains the ring
  with `while (ring_peek(r, &t, &at)) r->deq = at + 16;`. `ring_peek()`
  follows Link TRBs and only stops on a cycle bit mismatch. A ring of one
  Normal TRB followed by a Link TRB back to it (no toggle) never presents a
  mismatch, so the loop never ends. Every other ring walk in the file has a
  bound (256 commands, 64 TDs, guard counters); this one does not.
- **Guest trigger:** with `-usb`: enable a slot, address the device,
  configure an OUT endpoint (any endpoint context the guest supplies is
  accepted), put the two TRBs in RAM, ring the doorbell.
- **Impact:** the vCPU thread spins forever while holding the device lock;
  the other vCPUs, the timer, and on Windows the window thread (which takes
  the lock in `kick()`, `vslop.c:80-86`) stop. The VM is dead and the process
  has to be killed. Host-side denial of service.
- **Evidence:** confirmed by running: `tests/fuzz/repro/xhci-out-ring-loop`
  -> "libFuzzer: timeout" with the stack in `ring_peek` <- `xhci_doorbell`
  `dev_xhci.h:603`.
- **Status: fixed** (2026-12-17), the bound only - the loop is now
  `for (int n = 0; n < 256 && ring_peek(r, &t, &at); n++)`, matching the
  command ring's existing bound, which closes the DoS (the loop now always
  terminates). The fix direction's second half - completing OUT TDs with an
  error once instead of re-reading a stuck ring - is not done, so a
  pathological ring still re-does up to 256 iterations of wasted work on
  every subsequent doorbell ring rather than being resolved once; cheap, not
  a hang, but worth the follow-up. Re-verified with a standalone harness
  reproducing the exact pathological ring (a Normal TRB followed by a Link
  TRB back to itself, no cycle-bit toggle): the old loop logic does not stop
  within 100,000 iterations (the test's safety cap, to avoid actually
  hanging), the fixed logic stops at exactly 256 -
  `tests/fuzz/repro/xhci-out-ring-loop` itself was not re-run (no
  clang/libFuzzer in this environment).
- **Fix direction:** bound the loop like the others (e.g. 256 TRBs per
  doorbell), and complete OUT TDs with an error once instead of re-reading.

### SEC-005 - AHCI: PRD table read twice from guest memory; the second pass has no bound

- **Severity:** Medium. **Component:** AHCI, `src/dev/dev_ahci.c`.
- **Location:** `src/dev/dev_ahci.c:184-201` (`ahci_disk_xfer`, direct read path).
- **Description:** for reads, the first loop walks the PRD table (in guest
  RAM, via the pointer `t`) and decides that every buffer is whole sectors
  and valid RAM; the second loop walks the table again and does the
  transfer. The second loop is bounded only by `done < n`, not by `i <
  prdtl`, and uses `ahci_mem(a, k)` without checking it for NULL. Another
  vCPU can change the table between the two loops (the device lock does not
  stop vCPUs from writing their own RAM). With byte counts changed to 1, the
  second loop advances one byte per entry and reads `t + 0x80 + 16 * i` far
  past the table, up to 16 times the transfer size (4 MB transfers: up to
  64 MB), past the end of guest RAM into host memory; with an address changed
  to non-RAM, `disk_rw()` gets a NULL buffer.
- **Guest trigger:** two vCPUs (`-smp 2`, the documented configuration for
  Ubuntu and Windows): one issues AHCI reads in a loop, the other flips PRD
  entries. A race, but one the guest can retry without limit.
- **Impact:** out-of-bounds read of host memory beyond the guest RAM mapping
  (the values are used as guest addresses, and `ahci_mem()` validates those,
  so the read itself does not leak data directly); a crash when the read runs
  off the mapping, or with a NULL buffer when the disk is a VDI image
  (`vdi_rw` `memcpy`s into it; raw images go to `pread`/`ReadFile`, which
  fail with EFAULT). Host-side denial of service; leak potential low.
- **Evidence:** confirmed by running, with a two-thread reproducer rather
  than the (single-threaded) fuzzer: `tests/fuzz/race_ahci.c` calls the real
  `ahci_disk_xfer()` for a 16-sector read whose one-entry PRD table sits at
  the end of guest RAM, while a second thread flips the entry's byte count.
  It hits the race within a second: "heap-buffer-overflow ... READ of size 4
  ... 0 bytes to the right of" the guest RAM buffer, in `rd32_p` <-
  `ahci_disk_xfer` `dev_ahci.h:196`. Run: `tests/fuzz/build.sh race_ahci &&
  build/fuzz/race_ahci`.
- **Status: fixed.** `ahci_exec()` copies the command table (FIS, ATAPI
  packet and all PRD entries, at most 128 + 16 * 65535 bytes) out of guest
  memory once and runs the command on the copy only. As a second guard,
  `ahci_disk_xfer()`'s direct-read pass is bounded by `prdtl` and re-checks
  each buffer, so even a caller passing live guest memory cannot overrun.
  `race_ahci` (which calls `ahci_disk_xfer()` on live guest memory) now runs
  clean: three runs of about 650 million attempts each, no hit; a 90 s AHCI
  fuzz run found nothing.
- **Fix direction:** copy the PRD table out of guest memory once (it is at
  most 65535 * 16 bytes; or process it in chunks), then validate and use only
  the copy. Same rule everywhere a device reads a structure from guest RAM
  more than once.

### SEC-006 - Device lock held across long or guest-chosen waits

- **Severity:** Low. **Component:** BIOS, fw_cfg, TPM, e1000e.
- **Location:** `src/core/vslop_core.h:1609-1610` (INT 15h AH=86h),
  `src/dev/dev_fwcfg.c:101` (byte loop up to the RAM size),
  `src/dev/dev_tpm.c:141` (`TPMLIB_Process` under the lock),
  `src/dev/dev_e1000e.c:339-346` (TSO with MSS 1).
- **Description:** INT 15h AH=86h sleeps `CX:DX` microseconds with
  `host_sleep_ms()`, i.e. up to 71 minutes, while the vCPU holds the device
  lock. A fw_cfg DMA read copies byte by byte for as long as the destination
  is RAM (gigabytes). Expensive TPM commands (RSA key generation) run inside
  the MMIO write. A TSO descriptor with MSS 1 turns one 64 KB packet into
  65,000 segments, each checksummed and passed through the NAT, and one TX
  doorbell may process 65,536 descriptors.
- **Guest trigger:** one BIOS call, one DMA descriptor, one TPM command, one
  TX descriptor ring.
- **Impact:** the VM freezes for seconds to an hour; on Windows the window
  stops responding while the lock is held (`kick()` takes the lock). The
  guest hurts only its own VM, but for malware analysis it is a cheap way to
  stall the analysis.
- **Evidence:** by reading only.
- **Fix direction:** answer AH=86h with a timer instead of sleeping (or
  release the lock, or cap it); cap per-exit work (DMA lengths, segments per
  doorbell) and continue later; run TPM commands outside the lock (the CRB
  protocol allows "command still running").
- **Status: fixed** (2026-12-18, "Third review"): AH=86h without
  the lock and ended by reset/quit; fw_cfg DMA without a byte loop; TSO MSS
  below 64 refused. 2026-12-19 (WP-J, section "Resource budgets and
  locks"): TPM commands run on a worker thread without the lock; AHCI
  commands past 4 MB per register write run on a worker that lets go of the
  lock every 4 MB. 2026-12-19: the e1000e's transmit doorbell (TDT, TCTL)
  walks at most 1024 descriptors and 4 MB of work (bytes gathered from the
  guest plus bytes handed to the NAT, `E1K_TX_DESC_MAX`/`E1K_TX_WORK_MAX`)
  per register write; the rest of the ring continues from `e1k_poll()` on
  the next `machine_poll()`, from TDH on, so packet order holds (a packet
  being gathered waits in its queue). A single TSO packet is already
  bounded (64 KB, MSS >= 64). virtio-net was bounded before
  (`VNET_TX_PASSES`). Tested: `tests/test_e1000e.sh` (3000 packets in one
  write: 1024 + 2 polls, order, a packet across the pause; the byte
  budget), `tests/test_net.sh` with the e1000e on KVM, `make bench`
  per-MB counts unchanged. **Not run on WHP.**

### SEC-007 - IDE bus-master registers: shift by 32 or more (undefined behaviour)

- **Severity:** Low. **Component:** `src/dev/dev_ata.c`.
- **Location:** `src/dev/dev_ata.c:520` (`bm_in`), `src/dev/dev_ata.c:542-543` (`bm_out`).
- **Description:** a 2- or 4-byte access at offset 6 or 7 of a channel's
  bus-master block makes `off` reach 8-10, so the shift is `8 * (off - 4)` =
  32-48 bits on a 32-bit value. Undefined in C; on x86 the count is masked,
  so the value written to `bm_prd` is wrong but stays inside the variable.
- **Guest trigger:** `out dx, eax` to BAR4 + 6.
- **Impact:** none on memory; the PRD address register takes a wrong value.
- **Evidence:** confirmed by running: UBSan "shift exponent 32 is too large
  for 32-bit type" at `dev_ata.h:520`, found by the fuzzer in seconds.
- **Status: fixed** (2026-12-17). Both `bm_in()` and `bm_out()` now stop
  their byte loop at `off < 8`. Re-verified with a standalone harness
  reproducing the exact loop (not the full fuzz toolchain, which needs
  clang/libFuzzer not available in this environment): every `(off, sz)`
  combination reachable from a 1-4 byte access at offsets 4-7 runs clean
  under `-fsanitize=undefined -fno-sanitize-recover=undefined`, where the
  unfixed loop trips "shift exponent 32 is too large" on the same inputs.
- **Fix direction:** stop the loop at `off < 8`.

### SEC-008 - Disk range check `lba + cnt > nsec` can wrap

- **Severity:** Low. **Component:** `src/core/vslop_core.h`.
- **Location:** `src/core/vslop_core.h:1410` (`disk_rw`).
- **Description:** `lba` is 64-bit and guest-controlled through INT 13h
  AH=42h/43h (the packet's LBA is 64-bit); `lba = 2^64 - 1, cnt = 1` passes
  the check. The byte offset `lba * ssz` then wraps to a huge value, which
  `pread`/`ReadFile` and `vdi_rw` (block index >= `nblocks`) reject, so no
  memory is touched today. The check is the last line of defence for every
  disk path and should not depend on that.
- **Guest trigger:** INT 13h extended call with LBA near 2^64.
- **Impact:** none found beyond an error return.
- **Evidence:** by reading only.
- **Status: fixed** (2026-12-17). `disk_rw()`'s check is now `lba > d->nsec ||
  cnt > d->nsec - lba`, no sum to wrap. Re-verified with a standalone harness
  comparing old vs. fixed logic: the fixed check refuses `lba = 2^64-1, cnt =
  1` (the old check wrongly allowed it through), while both checks still
  agree on ordinary in-range, out-of-range and last-sector-of-the-disk cases
  - the fix does not change any legitimate request's outcome.
- **Fix direction:** `lba > nsec || cnt > nsec - lba`.

### SEC-009 - Guest-triggerable process exit (`die()`)

- **Severity:** Low. **Component:** platform layers.
- **Location:** `src/vslop_kvm.c:432,451,1253-1259` (triple fault, unknown
  exit, KVM internal error/emulation failure); `src/vslop.c:894,1131-1132`
  (triple fault); `src/vslop.c:799` (`CHECK(WHvRequestInterrupt(...))` with a
  guest-chosen MSI vector, destination and delivery mode); failed instruction
  emulation in `vslop.c` (`io_string()`, MMIO emulation) also ends in `die()`.
- **Description:** several guest-caused conditions end the process instead
  of resetting or ignoring. A triple fault resets a real PC; here it exits.
  For `WHvRequestInterrupt`, an MSI with a vector below 16 or an unsupported
  delivery mode may be rejected by WHP; `CHECK` turns that into an exit. That
  last one was not tried (no WHP machine in this review).
- **Guest trigger:** a triple fault (load an empty IDT, raise an exception),
  or programming an MSI with odd values on WHP.
- **Impact:** the guest ends its own VM. For malware analysis: an easy way to
  stop the run and lose state.
- **Evidence:** by reading only.
- **Status: partially fixed** (2026-12-17) - the triple-fault sites only, not
  the whole finding. `src/vslop_kvm.c:432` (an AP thread) and the CPU 0 loop's
  `KVM_EXIT_SHUTDOWN` case, and the matching pair in `src/vslop.c`
  (`WHvRunVpExitReasonUnrecoverableException`), now set `g_reset` instead of
  calling `die()`: CPU 0's own loop already checks `g_reset` at the top of
  the same loop (a same-thread, same-iteration request, nothing new to
  synchronize), and an AP thread that hits its own triple fault just stops
  touching its about-to-be-destroyed vCPU, the same way it already does for
  `a->stop`/`g_quit` - reusing `ap_stop()`'s existing, already-proven
  teardown path rather than inventing a second one. Not fixed: the "unknown
  exit reason" and KVM internal-error `die()` calls (genuine emulator bugs,
  not obviously something to silently reset past) and
  `WHvRequestInterrupt`'s MSI-rejection case (Windows/WHP-specific; "log and
  drop" needs deciding what WHP actually returns on rejection, not
  guessable blind). Verified by compiling the full Linux core clean
  (`-Wall -Wextra`); the Windows side could not be compiled at all in this
  environment (no Windows SDK, no MinGW), and the actual dynamic behaviour -
  does a real triple fault under multi-CPU KVM or WHP cleanly reset rather
  than crash or hang - needs a running session to confirm, which this
  sandbox cannot provide either.
- **Fix direction:** reset the machine on triple fault (`g_reset`, already
  there for keyboard-controller resets); log and drop interrupts WHP refuses.
- **Status update (2026-12-18):** refused MSIs are dropped on WHP
  (2026-12-17) and KVM, and a KVM MSI route refusal no longer ends vslop
  ("Third review", R3-6). Open: instruction-emulation failures on WHP and
  unknown exit reasons.
- **Status: fixed (2026-12-19, WP-G, branch wp-g-exits).** Nothing the
  guest does after it starts ends vslop any more. Every `die()` reachable
  while the machine runs - unknown exit reasons (both platforms, CPU 0 and
  the other CPUs), KVM internal errors (emulation failure) and failed
  entries, WHP's instruction emulator giving up (MMIO, port I/O, string
  I/O), exit reason 5 outside the gdb give-back, a failed
  `KVM_RUN`/`WHvRunVirtualProcessor`, and every KVM/WHP register or
  interrupt call made while running (`KRUN()`/`CHECK()`) - now calls
  `crash()`: the first reason is kept (`src/core/vm_crash.c`), every CPU
  parks at the control port's stopping point (`ctl_held()`), and the
  control port (`stat`: "crashed: REASON"; regs, read, text, screen,
  snapshot save; `resume` and `snapshot load` refused), the window (title
  "CRASHED: REASON", F11) and `-attach` stay up. `reset` makes a fresh VM
  (`machine_reset()` clears the crash); `poweroff` exits nonzero.
  `-on-crash exit` (the default when nothing could look: no `-control`,
  window, `-attach` or service - scripted runs) keeps the old exit. Still
  `die()`: start-up and option errors, and the hypervisor refusing to
  create a VM or a vCPU (`vm_create()`, also during a reset) - not
  guest-chosen, and with no VM there is nothing to keep. Out-of-memory
  `die()`s in the VDI reader stay (start-up, and a guest cannot grow them
  past the limits SEC-012 set). Tested: `tests/test_control.c`
  (`test_crashed`), `tests/test_crash_linux.sh` on KVM (a real emulation
  failure from `tests/crash_mmio.S`, -smp 2, and `VSLOP_DEBUG=crashtest`;
  reset, exit codes), and on WHP (2026-12-19, through the manager: a real
  WHP emulator failure on the I/O APIC page, and crashtest on CPU 0 and 1;
  reset recovers, exit code 1 after a crash, 0 after recovery).

### SEC-010 - Guest output reaches the host terminal unfiltered

- **Severity:** Low. **Component:** `src/vslop_kvm.c`, `src/vslop.c`, `src/core/vslop_core.h`.
- **Location:** `src/vslop_kvm.c:987-990` (`serial_tx` writes every COM1 byte
  to stdout), `src/core/vslop_core.h:235-237` (debug console port E9h writes every
  byte to stderr, registered on Linux at `vslop_kvm.c:1182`),
  `src/vslop.c:1521-1523` (Windows console switched to
  `ENABLE_VIRTUAL_TERMINAL_PROCESSING`).
- **Description:** escape sequences from the guest are interpreted by the
  host terminal. Depending on the terminal that allows changing the window
  title, writing to the clipboard (OSC 52), forging output that looks like
  vslop's own messages, and on old or buggy terminals more. Port E9h is one
  unbuffered write per byte, with no limit, to stderr (often a log file).
- **Guest trigger:** write bytes to COM1 or port E9h.
- **Impact:** host terminal manipulation; log flooding.
- **Evidence:** by reading only.
- **Fix direction:** an option (default for untrusted guests) that passes
  only printable text and a safe subset of CSI sequences; rate-limit or drop
  the E9h console unless asked for.
- **Status: fixed** (2026-12-18): always on, no option - `src/core/term_filter.c`
  for COM1 on the terminal and port E9h; E9h stops after 16 MB. Details in
  "Third review". The control port's `text` was already safe (it sends
  only 20h-7Eh); `tools/vslop_serial.py` filters what it prints (R3-1).

### SEC-011 - NAT gives the guest the host's loopback services

- **Severity:** Medium (for the malware-analysis use; Info otherwise).
  **Component:** user-mode NAT, `src/net/net_user.c`.
- **Location:** `src/net/net_user.c:9`, `src/net/net_user.c:165` (10.0.2.2 ->
  127.0.0.1).
- **Description:** connections to the gateway address are made to the host's
  127.0.0.1. Services that listen only on loopback because they trust local
  callers (development servers, database consoles, Docker or WSL APIs,
  browser debugging ports, local admin UIs) become reachable from the guest.
  The rest of the internet is reachable too; there is no way to turn either
  off other than `-net none`. QEMU's slirp does the same by default
  (`restrict=off`), so this is a design choice, not a bug, but it does not
  fit running untrusted guests.
- **Guest trigger:** `connect(10.0.2.2, port)`.
- **Impact:** the guest talks to host services that assume a trusted caller.
- **Evidence:** by reading only.
- **Fix direction:** a `-net user,restrict` (or default-deny for "Stage S")
  that drops gateway-to-loopback and optionally all outbound traffic, with an
  explicit allow list.
- **Status (2026-12-17):** `-net user,nohost` (`src/net/net_nohost.c`) refuses
  10.0.2.2, 127.0.0.0/8 and every address the host owns (asked of the host's
  stack by binding a UDP socket to it, cached 2 s), for TCP, UDP and ping;
  DNS through 10.0.2.3 still goes to the host's resolver. Not covered: a
  path back to the host from outside (a router's port forward), and
  services on all addresses reached through such a path. The default stays
  as QEMU's; an outbound allow list is not written. Tested on the NAT with
  a stub platform (`tests/test_nohost.sh`); not yet with a real guest.
- **Status (2026-12-18, owner's decision; external review F1, S1, S5, S6,
  D10):** fixed. `-net user` no longer reaches the host: the nohost rules
  above are the default (`g_net_nohost` starts at 1, so even a program
  that turns the card on without `net_option()` is closed), and
  `-net user,host` (`net = user,host` in `-config`, "Guest can reach this
  computer" in vslop-manager) opens it for the guests that need it - the
  stable development instance that drives `vslop_mgr.py`. `,nohost` is
  still accepted; `host` and `nohost` together are refused.
  `vslop_mgr.py` refuses `,host` for its instances and still writes
  `,nohost` out (older uploaded builds default to host access). With
  this, `-serial tcp:` (R3-9) and `vslop_ctl.py gdb-proxy`, which have no
  token, are reachable only from guests given `,host`. (2026-12-19:
  `-serial tcp:` can have a token now and `gdb-proxy` refuses non-loopback
  addresses; see "Control-plane transports".)
  Also: `-net user,restrict=internet` refuses every non-public IPv4
  address - RFC 1918, 169.254/16 (cloud metadata), 100.64/10, 192.0.0/24,
  198.18/15, besides loopback, 0/8 and multicast - for TCP, UDP and ping,
  and drops datagrams from them; DNS through 10.0.2.3 still works (that
  path is the NAT's own). The LAN stays reachable by default (owner: a
  desktop guest uses printers and NAS boxes). IPv6 (0.4): the same rules,
  see "IPv6 in the NAT".
  Host-socket limits (CODING.md 2.5): at most 1024 TCP connections (at the
  cap the one quiet longest is reset if quiet for 10 s, else the new one
  is refused), 128 connects in progress and 100 new connections a second
  in bursts of 400 (over those a SYN is left unanswered and the guest's
  TCP retries), 512 UDP sockets (the quietest is closed); before, the only
  bound was the host's own descriptor limit. `nu_sockets_open()` is the
  count a shared descriptor budget (virtio-fs, review D2) can use later.
  TCP initial sequence numbers come from `host_random()` instead of an
  LCG seeded by the clock. Tested: `tests/test_nohost.sh` (296 checks:
  default, `,host`, restrict, rate, connects in progress, both caps,
  distinct ISNs), `tests/test_net.sh` on KVM with both cards (`,host`:
  DHCP, ping, DNS, 16 MB both ways; default: 10.0.2.2 refused, DHCP and
  DNS work), fuzz target `net` (60 s; policy bits now in the input).
  Not run on WHP.

### SEC-012 - Untrusted `.vdi` images: header values drive huge allocations

- **Severity:** Low. **Component:** VDI parser, `src/disk/disk_vdi.c`.
- **Location:** `src/disk/disk_vdi.c:55-58` (block map), `:86-88` (first write to a block).
- **Description:** `nblocks` from the header sizes the block map
  (`malloc(nblocks * 4 + 4)`, up to 16 GB), but the read uses the 32-bit
  product `v->nblocks * 4`, which wraps for `nblocks >= 2^30`: the map is
  then only partly read, and the rest is uninitialised heap (each entry is
  still range-checked, so a wrong entry points to another block of the same
  file). `bsize + extra` (each up to 4 GB) is allocated with `calloc` on the
  first write to every unallocated block, and the 32-bit sum used for the
  write wraps. No out-of-bounds access was found, by reading or by fuzzing.
- **Guest trigger:** none; the input is an image file the user opens.
- **Impact:** an image file can make vslop allocate (and on Linux, with
  overcommit, touch) many gigabytes: the host runs out of memory.
- **Evidence:** confirmed by running for the allocations (libFuzzer
  "out-of-memory (malloc(17112760324))" from `vdi_open`); the wrap by
  reading.
- **Status: fixed** (2026-12-17), exactly as specified in "Fix direction".
  `vdi_open()` now rejects `bsize > 64 MiB`, `extra > 1 MiB` or
  `nblocks > 16 Mi` (generously above VirtualBox's real 1 MiB default and
  far below where any downstream 32-bit arithmetic could wrap), and checks
  that `off_map + nblocks*4` and `off_data + nalloc*(bsize+extra)` both fit
  within the actual file size. `vdi_block_at()`'s own per-block stride is
  also computed in 64 bits now, defense in depth on top of the caps rather
  than relying on them never changing. Re-verified with a standalone
  harness: the pathological `nblocks = 2^30` header from this finding's own
  description (whose 32-bit `nblocks*4` wraps to 0) is now rejected before
  reaching that line, a realistic 1 MiB-block/64 GB-disk header is still
  accepted (no regression), a `bsize+extra` near 2^32 is rejected, and a
  header claiming map/data areas past a small real file is rejected.
  `tests/fuzz/fuzz_vdi.c` itself was not re-run (no clang/libFuzzer in this
  environment); `tests/test_vdi.sh` needs `qemu-img`, also not available
  here, so the fix was not exercised through the real end-to-end VDI test
  either - only the standalone harness and a full-core compile.
- **Fix direction:** reject headers whose map or block size exceed sane
  limits (VirtualBox uses 1 MB blocks), compute sizes in 64 bits, and check
  that the map and data areas lie inside the file.

### SEC-013 - Minor robustness and hardening notes

- **Severity:** Info.
- **Windows `emu_memory()`** (`src/vslop.c:737`) has the same unchecked
  `g + n <= ram_size` as SEC-001; the address comes from WHP's instruction
  emulator and is below 2^52, so it cannot wrap today. Use the shared safe
  helper anyway.
- **TPM state file** (`src/dev/dev_tpm.c:108-122`): every NV write by the guest
  rewrites the whole state file on the host (guest-driven host disk writes;
  a guest can wear an SSD or fill a slow disk with I/O); `host_save_file()`
  replaces the path given on the command line and follows symbolic links.
  The state file is parsed by libtpms (third party), so a hostile state file
  is libtpms's attack surface.
- **Unchecked `malloc()` results** in host-side helpers (e.g.
  `src/vslop_kvm.c:924` `unescape()`), found by
  `gcc -fanalyzer`; command-line inputs only.
- **GUI thread reads device state without the lock** (`vga.reg`, guest RAM
  for the text screen) while vCPUs change it. A torn read can only give a
  wrong picture: `vga_fb_render()` re-checks the mode with 64-bit arithmetic
  before reading the framebuffer. Data race, no memory hazard found.
- **Status (TPM state file, 2026-12-19, for 0.3):** fixed. libtpms still
  hands vslop the whole permanent state after each NV change, but
  `tpm_nv_store()` (`src/dev/dev_tpm.c`) only keeps it in memory and marks
  it dirty. At most once a second `tpm_state_poll()` (from
  `machine_poll()`, under the device lock) copies the state and hands the
  copy to the TPM's writer thread, which writes it through
  `host_save_file()` without the lock (CODING 3.2: the fsync never stalls
  the vCPUs; one write pending at most). Since 2026-12-27 that is a thread
  of its own, not the command worker: a slow write (busy host disk, virus
  scanner) no longer holds up the guest's next command past its driver's
  timeout. A guest looping NV writes causes
  at most one file write (and fsync) a second instead of one per command.
  Pending changes are written at once, by the lock holder, before a
  snapshot is taken (the machine is paused; the file then holds the
  state the snapshot holds) and at every exit (`machine_save_state()`);
  a failed write marks the state dirty again and is tried again every 5 s
  and at exit, as before. **Accepted trade-off** (the owner's proposed
  fix): the guest is told an NV write succeeded before it is on the host
  disk, so if vslop itself is killed or crashes, or the host loses power,
  the file can miss the last second of NV changes (a TPM counter or NV
  index one step behind; for BitLocker, a recovery-key prompt at worst). A
  guest crash or reset loses nothing: vslop keeps running and writes on.
  Test: `tests/test_tpm.sh` (1000 NV writes write the file at most once a
  second - 1000 times on the old code -, a write due after a second, the
  pending change and a failed write written at exit; no write while the
  poll holds the device lock; the worker against the poll under TSan). The `host_save_file()` link note was fixed by
  AUD-13.

## Control-plane transports (WP-F, 2026-12-19)

External review F2 (first half), S1 (rest), S2 (token echo), S9; R3-9.
What a local program or a guest with `-net user,host` could reach of the
control plane, and what changed:

- **Local pipes** (`src/host/host_win.c`, `host_posix.c`;
  `host_local_*()` in control.h's contract). `-control pipe:NAME` and
  `-serial pipe:NAME`. Windows: `\\.\pipe\vslop-NAME`, access list
  `D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OWNER)` as attach_win.h's (OWNER:
  `-attach-owner SID`, else the process's user), one instance with
  `FILE_FLAG_FIRST_PIPE_INSTANCE` (a name another process already holds is
  refused, not shared - no pipe squatting) and `PIPE_REJECT_REMOTE_CLIENTS`;
  overlapped I/O so reads have a time limit. Linux: an AF_UNIX socket,
  `$XDG_RUNTIME_DIR/vslop-NAME` (used only if it is the user's and mode
  0700; else `/tmp/vslop-UID`, made 0700, refused if it exists otherwise)
  or a given path; the file made 0600 under `umask(0177)` then `chmod`;
  a peer of another uid (SO_PEERCRED, root excepted) is closed; a stale
  socket (connect refused, ours) is replaced, a live one refused; removed
  at exit. A pipe without `token=` asks for none: the access list is the
  check, and vslop greets first. No guest reaches a pipe (the NAT makes
  TCP connections only).
- **One session at a time** over both control listeners (each serves one
  client at a time as before; across the two, the session is taken at
  login, before any command runs, and a second login gets `ERR busy`), so
  the CPU-0 request slot, pause and gdb are never shared between two
  clients.
- **Tokens not printed when given** (S9): `control: listening on ...,
  with the token given`; only a token vslop made up is printed (the
  owner needs it). vslop-manager passes the TCP port's token in `vm.cfg`,
  so it no longer lands in `console.log`. Not done: an owner-only access
  list on `vm.cfg` itself, and a token file option (with pipes, a local
  client needs no token at all).
- **vslop-manager** uses `-control pipe:ID` for its own Reset and Shut
  down (no token, no TCP port needed); the Settings port is for the
  user's scripts. `CreateProcessW` now passes only the child's stdin and
  stdout/stderr handles (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`; plain
  inheritance only if the attribute list cannot be made), so no other
  inheritable handle the manager holds reaches vslop.exe or `vslop -create`.
- **`vslop_ctl.py gdb-proxy`** refuses any address but loopback (its port
  has no token) and warns on a Windows host, where guests with
  `-net user,host` reach 127.0.0.1 as 10.0.2.2; `gdb-stdio` (gdb's
  `target remote | ...`) is documented as the default.
- **`vslop_mgr.py list`** shows `token *` in place of each control token
  (the column stays for older clients); `token NAME` returns the control
  and serial tokens of one instance; the audit log records neither.
- Not covered: the TCP control port and the manager are still TCP (the
  bench's agent in a guest needs them; F2's second half, a relay through
  the manager, is P2). Traffic is not encrypted. The pipes' code ran on
  Linux (AF_UNIX, real KVM guest) and under Wine (named pipes: access
  list built, first-instance refusal, byte-mode overlapped I/O); not yet
  on real Windows, and Wine does not enforce the access list or
  `PIPE_REJECT_REMOTE_CLIENTS`. `vslop_ctl.py`'s Windows pipe client
  (`PeekNamedPipe` polling) never ran.

## VNC (-vnc, 2026-12-19)

`src/ctl/vnc.c`: an RFB 3.8 server (RFC 6143) for the VM's screen,
keyboard and pointer. A connected viewer has the console: it can type
anything, so it is the same trust level as the control port.

- **Where it listens**: 127.0.0.1 unless `-vnc ADDR:PORT` names another
  address, and then only with `,password=FILE` as well (vslop refuses to
  start otherwise). `-profile secure` refuses any non-loopback `-vnc`.
  A non-loopback listener prints a warning.
- **Authentication**: none on loopback without a password (any local
  program can connect, as with any local port; use a password or keep
  `-vnc` off on a shared machine). With a password: VNC authentication -
  a 16-byte challenge from the OS's secure generator, DES-encrypted with
  the password (1-8 characters; longer is refused, not truncated) as the
  key, compared in constant time. **This is weak**: DES with at most 8
  characters, open to offline guessing by anyone who records one
  exchange, and the session (screen, keys) is not encrypted or integrity
  protected. It stops a casual connection, not an attacker on the
  network. Documented in docs/USAGE.md "VNC" with an SSH tunnel as the
  recommended way across machines. A wrong password costs its connection
  and 1 s; a viewer has 30 s to finish the handshake. The password file
  is read once at start, before the process sandbox applies; its
  contents are wiped from the read buffer.
- **Resources**: at most 2 viewers (`VNC_MAX_CLIENTS`); a third gets the
  protocol's failure message and is closed. Each viewer's parser
  (`vnc_feed()`) keeps a 64-byte message buffer: fixed-size messages
  only; SetEncodings lists (up to 65535 entries) and ClientCutText (any
  length up to 4 GB) are walked through without being stored; an unknown
  message type or a colour-map/odd pixel format closes the connection.
  Update requests outside the screen are clipped to it. Frames are at
  most ~33 a second per viewer and are encoded from a copy of the screen
  (`display_render()`), so the guest's memory is read only under the
  device lock as for a screenshot; the encode buffer grows with the screen
  (8192x8192 at most, `DISPLAY_MAX_W/H`), and a failed allocation closes
  that viewer only.
- **Input**: keys go through the same routes as the window's (virtio/USB
  keyboard or PS/2 queue, which is bounded); pointer coordinates are
  clamped to the screen. Nothing a viewer sends reaches `die()`.
- **Sandbox**: the listening socket is made before the sandbox applies
  (Landlock ABI 4 forbids new TCP listeners afterwards); accept, send and
  receive were already on the seccomp allow-list for the control port.
  `tests/test_vnc_linux.sh` runs with the sandbox on.
- **Testing**: `tests/test_vnc.sh` (protocol unit test under ASan/UBSan:
  DES known-answer vectors, handshakes, malformed and oversized input);
  fuzz target `vnc` (`tests/fuzz/fuzz_vnc.c`: the parser with framebuffer
  updates in every pixel format, and the option parser; 150 s, 620k runs
  clean on 2026-12-19); `tests/test_vnc_linux.sh` on a real guest.
- Not reviewed by a second party yet.

## Network modes and packet capture (0.4, 2026-12-20)

`src/net/net_nohost.c` (`restrict=hostonly|isolated`), `src/net/net_dns.c`
(the NAT's own DNS answers), `src/net/net_pcap.c` (packet capture).

- **Who attacks it**: the guest - every frame it sends (and so every byte
  of a DNS query to 10.0.2.3 in isolated mode, and every frame written to
  a capture file), and the pace it sends them at; the owner's command
  line and vm.cfg name the capture FILE; a control-port client names a
  capture NAME. The far side of the NAT can make frames arrive that end
  up in the capture too.
- **The modes** are refusals in the same place as `,host` and
  `restrict=internet` (`nu_net_blocks()`, before any host socket is
  made): hostonly lets only 10.0.2.2 (the host's 127.0.0.1) and DNS
  through, and only accepts UDP replies from 127/8 or the resolver;
  isolated refuses everything, including DNS to the host's resolver.
  `-profile secure` never widens either (it only raises "no restriction"
  to internet only). Fail closed: hostonly with `,nohost` is refused.
- **DNS answers** (`net_dns_answer()`): one question, opcode QUERY, a
  name of labels 1-63 bytes, 253 characters at most, no compression
  pointer in the question; the query at most 1472 bytes; the answer at
  most 12 + the question + 16 bytes, into a buffer of at least 512; no
  state. Anything else: FORMERR/NOTIMP or no answer. A name with bytes
  other than letters, digits, `-`, `_` is answered NXDOMAIN without
  reaching the hook (`net_dns_entry`, none yet), so the hook gets only
  plain names. Fuzz target `dns`; `tests/test_nohost.sh` checks every
  length 0-299 with many byte values against the bounds.
- **The capture file** is a new host file. From the command line or
  vm.cfg (the owner's path; vm.cfg's relative to the VM folder, as
  `audio = wav:FILE`, and like it confined to that folder: an absolute
  path or `..` is refused, every `capture=` of the line checked,
  SEC-014): made with O_CREAT|O_EXCL|O_NOFOLLOW, mode 0600
  (Windows: CREATE_NEW, an access list of this user, SYSTEM and the
  administrators); an existing file is only emptied and reused when it is
  a regular file of this user's with one link (Linux: opened
  O_NOFOLLOW|O_NONBLOCK and checked with fstat on the open descriptor;
  Windows: FILE_FLAG_OPEN_REPARSE_POINT, no reparse point, folder or
  device, one link), else vslop does not start; on Windows a new file
  whose access list cannot be set is deleted again (fail closed). From the
  control port: a bare NAME in the capture folder (`capture_path()`), an
  existing file refused, as screenshots. Not `host_save_file()`: a
  capture is written incrementally for hours, not replaced at once; the
  create rules above are the same ones `host_record.c` uses for
  recordings.
- **Resources**: the guest controls how fast frames come. Each frame is
  copied into a 4 MB queue per card under the device lock; a frame that
  does not fit is dropped and counted (`stat`), never waited for. Frames
  over 262144 bytes are cut (the snap length). The file stops at
  `capture-max` MB (1-1048576, default 1024), with one log line; a failed
  write stops the capture with one log line. One writer thread per
  capture, which writes with no lock held. The guest never reaches
  `die()`: a failure ends the capture only.
- **Threads**: `ncap_frame()` on the vCPU (lock held), the writer takes a
  piece of the queue under the lock and writes it outside; start/stop on
  the control thread take the lock; the file handle is the writer's
  alone once it runs. The exit handler takes the lock (recursive) and
  writes what is left. `tests/test_net_capture.sh` holds the lock while
  4000 frames arrive (drops counted, no wait) and exits with the lock
  held (the queue still written).
- **What a capture holds**: everything the guest sent and received in
  clear, passwords included. The file is readable by this user only;
  sharing it is the owner's choice.
- **Sandbox**: the start-up capture file is made before the sandbox
  applies; `capture start` later makes its file in the capture folder,
  which the sandbox already allows for screenshots and recordings.
- Not reviewed by a second party yet.

## DNS control (0.4, 2026-12-20)

`src/net/net_dnsctl.c` (options, answer order, `redirect=`, `dns
reload`), `src/net/net_dnshosts.c` (the hosts file), `src/net/net_dnslog.c`
(`dns-log`), `src/net/net_dns.c` (queries, answers, the resolver's
replies read for the log). Options in docs/USAGE.md.

- **Who attacks it**: the guest - every byte of every DNS query to
  10.0.2.3 (the name above all, which ends up in the log), the pace of
  queries, the ports and IDs it uses, and every packet to a redirected
  IP:PORT; this computer's resolver (or whatever answers in its name) -
  the replies the log reads; the contents of the hosts file (a file the
  owner names, but often downloaded: a block list from the internet), and
  a vm.cfg from someone else naming `dns-hosts=`/`dns-log=` files; a
  control-port client (`dns reload`, `dns log`; it has the token).
- **The hosts file** is read whole once (at start before the sandbox, and
  on `dns reload` - the sandbox lets that one path be read), at most 1 MB;
  10000 names, names 253 characters, labels 63, only letters, digits,
  `-`, `_` (lower-cased); a NUL byte, a bad address, a malformed name or
  more entries stop vslop at start with the line's number, or keep the
  old entries on a reload. IPv6 lines are parsed (one `::`, groups,
  IPv4 tail, zone at most 32) into 16 bytes (0.4: AAAA answers); a
  `%zone` address is left out. Memory is bounded by the file
  (names arena at most its size, a 32768-slot table). The lookup hashes
  the name and each of its suffixes (at most 127): no scan of the file
  per query. The file is the owner's to point at: vm.cfg's `dns-hosts=`
  and `dns-log=` are confined to the VM's folder as `capture=`
  (`cfg_path_inside()`, SEC-014), the manager copies a file from
  elsewhere into the folder.
- **Answers**: built from the parsed copy of the query (`net_dns_parse()`:
  one question, labels 1-63, no compression in the question, at most 1472
  bytes), at most the question + 28 bytes, into the 1472-byte payload of
  the NAT's frame buffer. Once a card has DNS control (or is isolated), a
  query the NAT cannot read is answered here (FORMERR, NOTIMP, or
  NXDOMAIN for a name with other bytes or another class) rather than
  passed on; only logging changes no answer (everything goes to the
  resolver as before).
- **Redirects**: an address the owner names (not 0/8, 127/8, 224/4 and
  up, not the card's own 10.0.N.0/24), at most 16 per card. They map one
  IP:PORT to 127.0.0.1:HOSTPORT for that card only, ahead of the
  `restrict=` checks: an isolated card reaches exactly those ports and
  nothing else; vslop opens no listener. UDP replies are mapped back only
  when they come from 127.0.0.1 and the redirected port.
- **The log**: a guest name may hold any byte; every byte other than a
  letter, digit, `-`, `_` or `.` is written `\xHH`, so each line is
  printable ASCII, one line per query, and a name cannot fake a line, a
  `#` note or a terminal escape - stricter than `term_filter()`, which is
  what the control port's `dns log` and `stat` and the file all get. The
  guest controls the pace: 100 lines a second in bursts of 500, then one
  `# N queries not logged` line; a 256 KB queue per card (a line that
  does not fit is dropped and counted); the file stops at `dns-log-max`
  (1-4096 MB, default 64) with one log line. Forwarded queries wait for
  the resolver's reply in a table of 64 per card (oldest evicted, 5 s
  then `no-reply`), matched by the guest's port and the ID, so a guest
  can only confuse its own log lines. The resolver's reply is only read
  (`net_dns_reply()`: 32 records, 128 name steps, every offset checked;
  fuzz target `dns`). The file is made as a capture file (above: new
  0600 / this user only, an existing one reused only when it is a plain
  file of this user's with one link, a link refused); default name in
  the capture folder. One writer thread, which writes with no lock held.
- **Threads**: answers and log lines on the vCPU under the device lock;
  `dns reload` reads the file with no lock and swaps the table under it
  (`tests/test_net_dns.sh` runs a reloader against 3000 queries and the
  log writer under TSan); `dns log`/`stat` copy under the lock.
- **What the log holds**: every name the guest looked up - its browsing,
  in effect. Readable by this user only; sharing it is the owner's
  choice.
- **Not covered**: DNS over TCP, DNS to any server other than 10.0.N.3
  (a guest that asks 8.8.8.8 directly is not logged or controlled unless
  the card is isolated, where it reaches nothing), DNS over HTTPS.
  Over IPv6 (0.4) the same server is ::3 and answers AAAA from the
  hosts file and the sinkhole; `redirect=` stays IPv4 only, so a sinkhole
  meant to lead to a redirect should have an IPv4 address only.
- Not reviewed by a second party yet.

## IPv6 in the NAT (0.4, 2026-12-20)

`src/net/net_ip6.c` (the link: packet checks, NDP, Router
Advertisements, echo, ICMPv6 errors), the IPv6 parts of
`src/net/net_user.c` (TCP and UDP on the same engine, pools and sender
thread as IPv4), `nu_net_blocks6()` in `src/net/net_nohost.c` (where
IPv6 may go), `host_*6()` and `host_addr6_check()` in the platform files.
Option and addresses in docs/USAGE.md "IPv6". On by default;
`ipv6=off` drops every IPv6 frame as before.

- **Who attacks it**: the guest - every byte of every IPv6 frame, and its
  pace; the far side of the NAT (an IPv6 peer's TCP and UDP data, as over
  IPv4). The host's own network answers `host_addr6_check()` (which of
  its addresses a destination would leave from).
- **Packet checks** (`nip6_parse()`, fuzz target `net` with IPv6 seeds,
  `tests/test_net_ip6.c`): version 6, payload length within the frame;
  at most 4 extension headers, each length checked against what is left
  (hop-by-hop only first, destination options, routing only with no
  segments left); fragments, ESP, AH, "no next header" and unknown
  headers end the packet unanswered - no reassembly, so no reassembly
  memory. TCP and UDP only from the card's /64 (or from the guest's
  link-local address to the card's own ::2/::3), never to multicast.
  NDP needs hop limit 255 (RFC 4861) and is answered only for the NAT's
  three addresses; an echo only to them. Error messages are not sent for
  errors, for multicast destinations or for the unspecified source, and
  carry at most 1232 bytes of the packet (RFC 4443's 1280).
- **Work per frame**: one reply at most (an RA, NA, echo reply, RST or
  unreachable); RAs unsolicited once a minute. The NAT's TCP and UDP
  limits (connections, rate, connects in progress, sockets) count IPv6
  and IPv4 together.
- **Where it may go** (`nu_net_blocks6()`, tested per mode): never ::,
  ::1 and the rest of ::/96, IPv4-mapped (::ffff:0:0/96), link-local,
  site-local, multicast, 6to4 (2002::/16) and Teredo (2001::/32), which
  would carry IPv4 past the IPv4 rules; NAT64 (64:ff9b::/96) only where
  the IPv4 rules allow the address inside. `restrict=internet` also
  refuses fc00::/7, 64:ff9b:1::/48 and any address on one of this host's
  IPv6 networks; without `,host` this host's own addresses are refused;
  `hostonly` and `isolated` reach nothing outside the card's /64 (::2 is
  this host's ::1 only with `,host`; ::3 is the NAT's DNS). The host's
  answer is cached 2 s (16 entries); an address the host cannot place is
  refused. A refusal is a TCP reset or ICMPv6 "administratively
  prohibited" at once, so a guest falls back to IPv4 without waiting.
- **Default route**: the RA names the NAT a default router only when the
  host has an IPv6 route (asked at most every 10 s) and the mode lets the
  guest out; otherwise a guest has no IPv6 route and uses IPv4.
- **Sockets**: `AF_INET6` with `IPV6_V6ONLY`; the Linux sandbox's filter
  allows `socket()` for AF_INET6 besides AF_INET (nothing else changed).
  No listening socket. No ICMPv6 socket (ping is not carried).
- **Threads**: as IPv4: frames from the guest on the vCPU under the
  device lock, host data on the poll and the sender thread
  (`tests/test_net_thread.sh` unchanged and passing).
- **Not covered**: a LAN address beyond this host's own /64s (a routed
  site prefix) is not recognised as LAN by `restrict=internet` - see
  "Open items"; the guest's own address is predictable (SLAAC from the
  MAC), as on any NAT.
- Not reviewed by a second party yet.

## Internal networks (0.4, 2026-12-20)

`src/net/net_inet.c` (the switch, members, hellos), `src/net/net_inet_proto.c`
(names, member files, the datagram format, the MAC table),
`src/net/net_seal.c` (the standard AEAD ChaCha20-Poly1305, RFC 8439
section 2.8, written from the RFC; checked against its ChaCha20, Poly1305
(with appendix A.3's edge cases) and AEAD vectors, and against Python's
`cryptography` on 300 random inputs at every test run), `host_inet` in `src/host/host_posix.c` /
`host_win.c` (the folder, the socket). Options in docs/USAGE.md
"Internal networks".

- **Who attacks it**: the guest - every frame it sends (length, MAC
  addresses, pace); the other guests on the same network - every frame
  they send arrives here; other users and programs on this computer -
  any datagram to a member's 127.0.0.1 port, a port squatted after a
  vslop ended, files they could place; the member files themselves (this
  user's, but parsed as input). Not covered: a program running as this
  user (it can read the keys, as it can read the VMs' disks), and an
  administrator.
- **What a guest can do to another guest on the network**: what it could
  on a real Ethernet switch - send them anything, ARP-spoof, flood, claim
  their MAC address so the switch sends it their unicast frames. Guests on
  one internal network trust each other as machines on one LAN do; to
  keep two guests apart, put them on different networks. A guest reaches
  nothing else: there is no NAT, no DHCP, no DNS and no route to the host
  or the LAN behind the card.
- **The folder** is the only rendezvous: Linux
  `$XDG_RUNTIME_DIR/vslop-net/NAME` (else `/tmp/vslop-UID/vslop-net/NAME`),
  each level made 0700 and then checked with `lstat()` (a folder, this
  user's, no group or other bits, not a link); Windows
  `%LOCALAPPDATA%\vslop\net\NAME` with an owner-only ACL on `net` and
  `NAME`, a reparse point refused. NAME is checked first (1-32 of
  `[A-Za-z0-9._-]`, no leading or trailing dot, no Windows device name),
  so it is one path component. A member file is written through
  `host_save_file()` and made this user's only; it holds the port and a
  256-bit key from the system's random source (no random numbers: start
  refused). Other users can neither read the keys nor add a file.
- **Member files read at start** (`inet_member_parse()`): at most 256
  bytes, the exact layout `vslop-internal-network 1`, `port N`
  (1024-65535, no leading zero), `key` + 64 lower-case hex digits;
  anything else is left alone with a log line. A file whose port can be
  bound is stale and removed. More than 15 others: start refused (at most
  16 members). Fuzz target `inet` checks that whatever parses is written
  back the same.
- **Datagrams**: anything not from 127.0.0.1 is dropped and counted. The
  format is a 16-byte header (`VSI1`, type, a 3-byte salt, an 8-byte
  sequence), the ciphertext and a 128-bit Poly1305 tag: AEAD_CHACHA20_POLY1305
  with a 256-bit key, the header as AAD and its bytes 4-15 (type, salt,
  sequence) as the 96-bit nonce; the tag is compared in constant time
  before anything is decrypted, and a refused datagram leaves no
  plaintext behind. Frames are sealed under the sender's key with nonce
  02 000000 || sequence, the sequence counting up from 1; the key is
  random and new at every start (it is never stored past the run but in
  the member file, which is removed at exit), so a nonce never repeats
  under one key, also across restarts, and no counter needs to be kept.
  The receiver finds the peer by the source port and refuses a sequence
  not above the last one it took from that peer (a replay, or a datagram
  from a squatted port). Hellos are sealed under the receiver's key
  (several senders share it) with nonce 01 || 88 random bits: a billion
  hellos to one member (16 a second for two years) share a nonce with a
  chance below 2^-29. The type byte keeps the two nonce spaces apart.
  Hellos carry the sender's id and key, so the receiver learns a new
  member without reading files at run time.
  A local attacker without the keys can therefore neither read a frame,
  nor inject one, nor make itself a member; what it sees on a squatted
  port of a gone member is at most hellos it cannot open (frames go only
  to peers that sent a valid hello within 5 s). Lengths: a frame 14-9018
  bytes, a hello exactly 48; every other length refused and counted.
  Replaying a captured hello (capturing loopback traffic needs an
  administrator) only keeps a peer marked live; it delivers nothing.
- **Bounds**: 16 members (15 peers per card); a learning MAC table of 64
  entries per card, unicast source addresses only, entries aged out after
  5 minutes and dropped when their peer is forgotten (60 s silent);
  256 datagrams read per poll; a guest that has no room for a frame
  leaves datagrams in the socket (1 MB), and on the once-a-second hello
  tick they are read and dropped (counted), so hellos still get through;
  a full peer socket drops the frame and counts it (vslop never waits on
  a peer). Each frame from the guest is sealed once, then sent to one
  peer or every live one.
- **Threads**: everything on the vCPU/poll path under the device lock;
  `stat` copies under the lock; `inet_active()` (the platform's timer)
  reads one int per card. The socket is made before the sandbox applies
  (seccomp refuses `bind()` later), the folder is added to the sandbox
  for the exit's file removal.
- **Not run on Windows yet**: the folder ACL, Winsock's loopback path
  under the Windows sandbox. `tests/test_net_inet.sh` runs the Windows
  folder and socket code under Wine, which does not enforce ACLs.
- Not reviewed by a second party yet.

## The instance manager (tools/vslop_mgr.py, 2026-12-17)

`tools/vslop_mgr.py` runs on the host and starts vslop processes for a
client in a vslop guest. Whoever reaches it with its token runs vslop builds
of their choosing on the host, with arguments of their choosing: that is its
purpose, so the token and network position are the whole boundary. Design:

- Listens on 127.0.0.1 only unless `--listen` says otherwise (warned). Only
  guests with `-net user,host` reach it, through 10.0.2.2 (since 2026-12-18;
  before, every `-net user` guest did); every instance it starts gets
  `-net user,nohost` (`,host` refused; SEC-011), so test guests - which run
  untrusted builds and guests - cannot reach it, their own control port, or
  other instances'. The stable development instance is the only one that
  should run with `,host`.
- Source allowlist (2026-12-19; S2/F2): `--allow ADDR[,ADDR]`
  (addresses or networks), default loopback (127.0.0.0/8, ::1) plus the
  address it listens on (none more when that is 0.0.0.0). Any other
  source is answered `ERR not allowed` and closed right after accept(),
  before a byte is read; the audit log gets one line per source a minute
  (with a count), so a flood cannot grow it without bound. Guests reach
  the manager through vslop's NAT, so they arrive from 127.0.0.1: the
  allowlist does not tell the stable guest from another `,host` guest -
  `-net user,nohost` on every test instance does (above).
- Token first, compared with `hmac.compare_digest` over SHA-256 digests
  (constant time; the length sent does not change the time either);
  16-128 characters; random if not given. Lines limited to 4 KB; the
  token line must be complete within 10 s of connecting (a client
  dripping one byte at a time is cut off then), each later line within
  600 s; at most `--max-input-kb` (1 MB) of command bytes per connection
  (uploads apart); at most `--max-clients` (4) connections. Timeouts and
  limits close the connection and are logged.
- Uploads: per file `--max-upload-mb` (64), SHA256 checked, stored by
  hash, never overwritten, must be a 64-bit PE file (`--exe *.exe`); at
  most 2 at once; each must arrive within 60 s + 1 s per MB (else the
  connection is closed and the partial file deleted; leftovers from a
  manager that ended mid-upload are deleted at start); refused before
  `OK send` when the stored builds plus uploads in progress would exceed
  `--max-builds` (32) or `--max-builds-mb` (1024 MB), or leave less than
  `--min-free-mb` (1024 MB) free on the manager's drive (the bench's D:
  ran full once). Tests: `limits_cases()` in `tests/test_mgr.py` (each
  limit, the allowlist with a LAN address, the deadlines with
  `VSLOP_MGR_TEST_TIMEOUTS`, a test-only override).
- Starts: an argument list without a shell; only vslop's options; files
  resolved with `os.path.realpath` (symlinks, junctions) and required inside
  the allowed folders, read-only use separated from writable; Windows device
  names, streams (`a:b`), UNC and `\\?\` forms, and names ending in a dot or
  space refused; `--protect` paths refused also through hard links (same
  device and inode); a file in use by another running instance refused;
  `-control` and `-serial tcp:` forced to 127.0.0.1, `-control` given a
  random token, `-serial tcp:` too when the build knows serial tokens
  (2026-12-19); `pipe:` refused for both (a guest could not reach it).
- `list` shows no tokens (2026-12-19; S2): `token NAME` gives one
  instance's control and serial tokens.
- Every command and its result in `DIR/audit.log` (tokens masked; a
  refused login logs only that it was refused, never what was sent).
- Not covered: the traffic is not encrypted (it stays on the host); a file
  could be swapped for a link between the check and vslop opening it, but
  nothing the client controls can create links in the allowed folders; a
  vslop build itself is trusted code once started - a malicious build runs
  with the user's rights (the client could upload any 64-bit program; the
  PE check only stops accidents). Tested on Linux only (`tests/test_mgr.sh`).

## Patterns

What the findings have in common, and which of them a memory-safe language
would have prevented. This is meant as input for the C-or-Rust decision, not
as a recommendation.

**1. Guest address -> host pointer, written six times.** Each DMA-capable
device has its own "guest-physical range to host pointer" helper: `chk()`
(core BIOS), `fwcfg_gpa()`, `ahci_mem()`, `xhci_ptr()`, `e1k_dma()`, and
`emu_memory()` on Windows. `ahci_mem()`, `xhci_ptr()` and `e1k_dma()` check
`a + n` for overflow; `chk()`, `fwcfg_gpa()` and `emu_memory()` do not, and the first two
of those are the two Critical findings (SEC-001, SEC-002). One shared, tested
helper would have prevented both.

**2. Raw pointers into guest RAM.** Devices keep `uint8_t *` pointers into
guest memory and read structures (PRD tables, descriptors, TRBs, packets)
through them, sometimes more than once (SEC-005). In the multi-vCPU
configuration, guest RAM changes under the device's feet: anything read twice
can differ. Reading each structure once into a local copy, as xHCI does for
TRBs, removes the class.

**3. State that assumes "the device that started the command is still
selected"** (SEC-003): a NULL pointer that one entry point checks and the
next does not.

**4. Unbounded work per VM exit** (SEC-004, SEC-006): loops whose bound comes
from guest data, and waits done while holding the single device lock.

**5. Integer width and wrap** (SEC-007, SEC-008, SEC-012): 32-bit products
of 32-bit header or register values, shifts by computed amounts.

**What Rust would change, finding by finding** (safe Rust, guest RAM as a
slice `&mut [u8]` or a bounds-checked accessor type, as in rust-vmm's
`vm-memory`):

| Finding | Class | In safe Rust |
|---|---|---|
| SEC-001, SEC-002 | out-of-bounds write/read via wrapped bounds check | Prevented as memory corruption: `ram[a..a+n]` panics (or `checked_add` fails); in release builds `a + n` wraps silently as in C, but the slice index then catches it. The escape becomes a crash (DoS) unless the code is also written correctly. |
| SEC-003 | NULL dereference | Prevented at compile time: `Option<&Disk>` must be matched. |
| SEC-005 | double fetch from shared guest memory, then OOB read | The OOB read is prevented (bounds-checked indexing). The double fetch itself is not: guest memory shared with a running vCPU is outside Rust's aliasing model and needs volatile/explicit copies in any language (`vm-memory` makes the copy explicit). |
| SEC-007 | shift overflow | Debug builds panic; release builds mask like x86. `checked_shl` / `wrapping_shl` make the intent explicit. Not a memory issue in either language. |
| SEC-008, SEC-012 | integer wrap | Debug builds panic on overflow, release builds wrap (unless `overflow-checks = true`). Allocation of guest-sized buffers fails the same way. |
| SEC-004, SEC-006 | unbounded loop, lock held | Not prevented. |
| SEC-009 | process exit on guest events | Not prevented (a `panic!` is the Rust equivalent of `die()`). |
| SEC-010, SEC-011 | terminal escapes, NAT policy | Not prevented (design). |

Of the 12 findings SEC-001 to SEC-012 (SEC-013 is notes), 4 are
memory-safety bugs in the strict sense (SEC-001, -002, -003, -005); safe Rust
would have turned the first two from code execution into a crash and made the
other two impossible or a panic. Those 4 include both Critical findings. The
remaining 8 (hangs, lock holding, process exits, integer logic, policy) would
need the same fixes in Rust. A port also brings costs this review did not
weigh: the hypervisor APIs (WHP, KVM ioctls), libtpms and the Win32 GUI are C
interfaces and would be `unsafe` FFI, and the existing code (about 10,000
lines) would have to be rewritten and re-tested on both platforms.

Staying in C, the findings suggest a small set of rules that would have
caught most of them: one overflow-safe guest-memory accessor that returns a
copy or a checked span; every loop over guest data bounded by a constant;
fuzz harnesses (this one) kept building in CI; `-fsanitize=address,undefined`
builds for the test suite.

**Done (2026-12-16): the shared accessor.** `src/core/guest_mem.h` is now the only
code that turns a guest-physical address into a host pointer: `gpa_ptr()`
(low or high RAM), `gpa_low()` (low RAM), `gpa_read()`/`gpa_write()`
(copies), `gpa_fixed()` (addresses vslop chooses; stops vslop if out of
range) and checked `rd8`...`wr32` (outside RAM: loads read as all ones,
stores are dropped). The six separately written checks (`chk()`,
`ahci_mem()`, `xhci_ptr()`, `e1k_dma()`, `fwcfg_gpa()`, `emu_memory()`) and
all 45 direct `ram + x` / `ram[x]` uses now go through it; `xhci_ptr()`
remains as a wrapper that adds the bus-mastering check.
`tests/test_guest_mem.sh` (part of `make test`) tests the helpers at every
RAM edge, the hole below 4 GB, addresses near 2^64 and 2 million random
ranges against a 128-bit reference, under ASan/UBSan, and fails the build if
any source file other than `guest_mem.h` uses `ram` directly (the platform
layers' allocation and mapping lines are marked `guest-ram-setup`).

## Fuzzing

### Harness

`tests/fuzz/fuzz_vslop.c` includes `src/core/vslop_core.h` unchanged, with a stub
platform layer: guest RAM is a `malloc`'d buffer (2 MB low + 64 KB above
4 GB, plus 128 KB firmware for fw_cfg), so AddressSanitizer flags any access
outside it; disks are memory images (512 sectors of hard disk, a 512 KB CD,
a floppy, optionally the hard disk as a dynamic VDI); time is a virtual clock;
host sockets return data and events the input supplies; `die()` aborts, so a
guest-reachable `die()` is reported as a crash. Each input resets the machine
(`machine_reset()` plus the state it leaves alone), places the PCI BARs, turns
bus mastering on, tiles guest RAM with an input-supplied pattern (so DMA
structures at any guessed address hold fuzzer data), then runs up to 1000
operations: port in/out within the target's port ranges, MMIO at the
target's BARs, PCI configuration of any function, writes into guest RAM,
clock steps, `machine_poll()`, and target-specific host events (keys, mouse,
serial input, network data, BIOS calls with chosen registers). The format is
documented at the top of `tests/fuzz/make_seeds.py`, which also writes the
seed corpora (`tests/fuzz/corpus/<target>/`, 59 driver-like inputs: an AHCI
command list with PRDs, xHCI enumeration of the tablet, e1000e TX/RX rings
and TSO, a NAT TCP session, fw_cfg DMA, TPM2_Startup/GetRandom, BIOS calls)
and the reproducers (`tests/fuzz/repro/`). `tests/fuzz/fuzz_vdi.c` fuzzes
the VDI parser on its own (image bytes + read/write requests).

Targets: `legacy` (PIC, PIT, port 61h, CMOS/RTC, i8042 + host key/mouse
input, UART, CRTC, VGA ports/DISPI/MMIO + the renderer, PCI configuration, PM,
I/O APIC), `ide`, `ide2` (IDE with the master always selected, so the fuzzer
gets past SEC-003), `ahci`, `e1000e` (with the NAT behind it), `net` (NAT
alone: guest frames and host socket events), `xhci` (+ HID tablet and
keyboard), `fwcfg`, `tpm` (CRB over libtpms, which is not instrumented),
`bios` (INT 08h-1Ah, 74h with chosen registers), `vdi`.

### Build and run

    tests/fuzz/build.sh                  # all targets -> build/fuzz/fuzz_<target>  (also: make fuzz)
    tests/fuzz/run.sh xhci 900           # 15 minutes; artifacts and log in build/fuzz/xhci/
    tests/fuzz/run.sh all 300            # every target, one after the other
    build/fuzz/fuzz_bios tests/fuzz/repro/bios-int13-flat-wrap      # one reproducer
    OUT=build/fuzz/asan EXTRA_CFLAGS=-fno-sanitize=undefined tests/fuzz/build.sh bios
                                         # a variant build (other flags, other directory)
    tests/fuzz/build.sh race_ahci && build/fuzz/race_ahci           # SEC-005

The toolchain needs clang with libFuzzer. This machine had none installed, so
clang 14 was unpacked from Ubuntu's packages into `build/toolchain/` (no root
needed; `build.sh` finds it there). Sanitizers: `-fsanitize=fuzzer,address,undefined`
with UBSan in recover mode (it reports and continues; `run.sh` restarts
libFuzzer after each crash, so a known bug does not end a run; LeakSanitizer
is off). libFuzzer's `-fork` mode lost crash files and crashed at start for
some targets here, so the restart loop is the default.

On this machine (kernel 6.8) the clang 14 binaries crash at start, before
any output, in about one run in four: ASan's start-up does not cope with the
kernel's larger address randomisation. That is not a vslop bug. Run a single
reproducer as `setarch -R build/fuzz/fuzz_bios FILE` to avoid it.

### Runs (2026-12-16, 8 cores, up to 10 targets at once)

| Target | Time | Executions | Edges (whole binary) | Crashes / hangs / OOM | Root causes |
|---|---|---|---|---|---|
| legacy | 30 min | 1.58 M | 2027 | 0 | - |
| ide | 15 min | 0.81 M | 1964 | 90 crash files | all SEC-003 (`atapi_packet` :308, `bm_run` :463); UBSan SEC-007 |
| ide2 | 15 min | 1.17 M | 1988 | 0 | UBSan SEC-007 only |
| ahci | 30 min | 2.00 M | 2442 | 0 | - |
| e1000e | 30 min | 1.19 M | 2478 | 0 | - |
| net | 30 min | 1.46 M | 2152 | 0 | - |
| xhci | 30 min | 2.23 M | 2358 | 0 | - |
| fwcfg | 15 min | 0.45 M | 1085 | 7 crash files | all SEC-002 (`fwcfg_dma` :101), first after about 8 minutes |
| tpm | 30 min | 0.51 M | 1282 | 0 | - |
| bios | 30 min | 0.53 M | 2033 | 0 | - |
| vdi | 15 min | 0.21 M | 204 | 32 OOM | all SEC-012 (`vdi_open` map allocation) |

In all about 4.5 CPU-hours (35 minutes of wall time in two rounds). Speeds
were 250-1,400 executions per second per target (each input resets the
machine and rewrites 2 MB of RAM). Every saved crash was re-run and sorted by
sanitizer report and stack; there was no crash without a root cause listed
here (some re-runs printed only "Segmentation fault" because ASan's handler
itself failed under load; run alone, they gave the same SEC-003 stacks).
After the runs every final corpus was replayed with UBSan in report mode: the
only undefined behaviour reported is SEC-007.

Coverage of the device code reached by the final corpora (functions / edges
of the device's own file, from `-print_coverage=1`): `dev_xhci.h` all 19
functions, 691/1010 edges; `dev_ahci.h` 19 functions, 617/1077; `dev_e1000e.h`
20, 523/873; `net_user.h` 688/1321 edges (all functions but `nu_udp_close`);
`dev_ata.h` 791/1524 (ide2); `dev_fwcfg.h` 118/193; `dev_vga.h` 225/339;
`dev_ioapic.h` 46/61; `dev_pm.h` 41/62; `usb_hid.h` 170/359; the BIOS part of
`vslop_core.h` 1219/3209 (the file also holds the loader and device code the
`bios` target does not drive).

**What the fuzzer found and did not find.** Found by itself: SEC-002,
SEC-003, SEC-007, SEC-012. Not found in its time, though reachable from the
inputs it can express: SEC-001 (needs a 64-bit address near 2^64 inside a
correct EDD packet) and SEC-004 (needs a configured OUT endpoint and a Link
TRB pointing back); both were found by reading and confirmed with the
hand-written reproducers. SEC-005 cannot be found by a single-threaded
harness.

**Not covered by fuzzing:** the platform layers (`vslop.c`, `vslop_kvm.c`:
VM-exit decoding, WHP instruction emulation, MSR/CPUID exits, the window and
clipboard paste); several vCPUs and every race other than SEC-005; the Linux
loader and El Torito boot (host files, trusted); `-net user` against real
sockets (the stub returns whatever the fuzzer says, which covers parsing but
not host socket behaviour); libtpms internals and the TPM state file parser
(third party, not instrumented); OVMF/firmware images; raw and ISO images
(they are not parsed by vslop beyond El Torito).

### Internal network switch, DNS control, linked clones (2026-12-31)

`inetsw` (`net_inet.c`: peers, hellos, sequence numbers, the MAC table),
`dnsctl` (`net_dnsctl.c`, `net_dnslog.c`: queries, the resolver's replies,
the log) and `links` (`linked-clones.cfg`), written in the review of
2026-12-20. On today's code only their 17 seeds have run (gcc, ASan and
UBSan, `tests/test_fuzz_repro.sh`), clean; no longer run yet.

### VirtualBox snapshot chains (2026-12-17)

`-hda` now also takes chains of differencing `.vdi` images and a VM's
`.vbox` file (`src/disk/disk_vdi.c`, `src/disk/disk_vbox.c`): more untrusted input,
from several files. Rules in the code: every header value and block map
entry is checked as before (SEC-012), plus no overlap of header, block map
and data, no data block used twice, allocated count within the block count;
chains are at most 64 images, loops are refused, each parent must carry the
UUID and modification UUID its child recorded; parents and any image with
children are opened read-only and never written (an in-memory overlay takes
the guest's writes, capped at 4 GB); the image to be written is re-opened
and its header compared again before use. The `.vbox` reader bounds file
size (16 MB), nesting (256), items (4096 each) and attribute values (4 KB)
and refuses malformed XML instead of guessing. A `.vbox` location can name
any path on the host; vslop only uses a file there whose VDI header carries
the UUID the chain asks for, so a VM folder cannot pull in an unrelated disk
without knowing its UUID. Not handled: a location naming a FIFO or device
would be opened (read-only) and could block.

`tests/fuzz/fuzz_vdi.c` now builds chains from up to five in-memory files
(a `.vbox` and four `.vdi`, in a VM folder layout), emulates Windows' file
share rules, and aborts on a broken write rule (a write through a read-only
handle, a writable handle other than the disk's own, any other file
changed). Runs: 2 x 5 minutes, 4.06 M executions, no crash, no UBSan report
(the second run on the final harness: 2.25 M, coverage 1773 edges).

### Disk snapshots: snapshots.cfg (2026-12-19)

`vslop -snapshot` and `-config` read `snapshots.cfg` from the VM folder
(`src/disk/disk_snap.c`), and disk_vdi.c reads it when it opens an image
in a VM folder: a new untrusted file. It goes through vm.cfg's lexer with
its own limits (512 KB, 8192 items; UTF-8, line length as before), then
`ds_check()`: counts bounded (9 disks, 200 snapshots, 2048 images, depth
60), every reference to an existing image or snapshot, no loops, raw images
only at the bottom, unique UUIDs and names, each chain ending at its own
disk. Paths are taken relative to the VM folder. (Until the 0.2.0 audit
an image path could name any file, and a raw base was used if only its
size matched: AUD-02 below. Since then a snapshot image is always
`Snapshots/{UUID}.vdi`, a raw image one of the disk lines, and every file
the list names must be inside the VM folder or a disk vm.cfg names.) Files are
deleted only when they are `Snapshots/{UUID}.vdi` in the VM folder and
their header is a differencing image with that same UUID, so a crafted
snapshots.cfg cannot make vslop delete or merge into an unrelated file
(a merge writes into an image the chain already opened read-write).
Fuzz target `snaptree` (`tests/fuzz/fuzz_snaptree.c`): parse, check,
write back, parse again, must be identical; `tests/test_disk_snap.sh`
part 5 runs damaged files.

### Static analysis

- `gcc -fanalyzer` (GCC 11.4) on `src/vslop_kvm.c` (with the whole core):
  10 warnings, all "possibly-NULL" from the unchecked `malloc()` in
  `unescape()` (`vslop_kvm.c:924`, command-line input; SEC-013).
- `clang --analyze` (clang 14) on the same: 7 warnings. `disk_vdi.h:46,58`
  (null `v` after `die()`; uninitialised map entry): the first is a false
  positive because the analyser does not know `die()` does not return, the
  second is the 32-bit wrap in SEC-012. `vslop_core.h:1785,1903` and
  `vslop_kvm.c:235,274`: false positives of the same kind (a value used after
  a `die()` or after a successful `recvfrom()`).
- cppcheck and scan-build were not available.

## Review of 0.7.0-rc1 (2027-01-02)

An outside source review of the release candidate (commit `f4087dd0`): no
way out of the VM and no live compromise found. Each finding was checked
in the code first.

| Finding | Severity (the review's) | State |
|---|---|---|
| R1: a VM folder or state file with an explicit grant to another Windows user counted as private | High | fixed: `wacl_is_private()` looks at every grant; only a service's or the VM's own account and the owner keep theirs; before each start the same is done for what the folder holds (snapshot folders too, left-over inherited grants too), and a file another user owns stops the start (`win_acl.h`; vslop-manager --selftest, on real Windows in CI) |
| R2: `-engine hcs` ran on when its administrator privileges could not be removed | Medium | fixed: the VM is stopped; also when Windows does not say whether the token is elevated (test_hcs_wine.sh) |
| R3: a Linux thread could count as inside the Landlock rules without being so | Medium | fixed (test_sandbox_thread.c). A kernel with Landlock that refuses a thread stops vslop (owner, 2027-01-02); a kernel without it is noted, as documented |
| R4: unchecked path joins with a long `%LOCALAPPDATA%` (vTPM's private folder) | Medium | fixed: checked before a folder is made (test_hcs_wine.sh) |
| R5: "no LAN" says more than `restrict=internet` does | Medium | the message says what is refused; a list of own LAN prefixes is open (below) |
| R6: pointer arithmetic past the buffer in the OVF reader | Low | fixed (test_ova.c) |
| R7: a no-replace rename could replace on file systems without that operation | Low | fixed: the name is taken first (test_virtiofs.sh, a second build) |
| R8: a size change could open a device in a shared folder before refusing it | Low | fixed for size changes (test_virtiofs.c). Opening a file still looks first and checks again after the open: only a program on the host can swap the entry between the two |
| C1, C3, C4, C7: release checks, review paths, test reuse | High to Low | fixed (test_ci_policy.sh, test_ci_reuse.sh) |
| C2: the WHP runner took jobs from other branches | Medium | partly: `whp-bench.yml` runs for bootstrap only, which stops mistakes; who may push a branch could still change that line there. The rest is the owner's: the runner off when it is not needed |
| C5: no Authenticode signature | Medium | open: AUD-06 |
| C6: no watch for known holes in the bundled native parts | Medium | open: docs/AUTOMATION_PLAN.md (OSV-Scanner) |

## The 0.2.0 audit (2026-12-19)

An independent, AI-assisted review of the 0.2.0 code (commit `dafe81f`) by a
different model than the one that writes vslop. The full report is
docs/audit/0.2.0/ (website: docs/audit.html); what the findings teach the
process is docs/audit/0.2.0/11_lessons.md. 25 findings: 0 Critical, 2 High,
5 Medium, 13 Low, 5 Info. Every one was confirmed in the code before it was
fixed, with a regression test that fails on the old code; all are fixed for
0.2.1 except AUD-06.

### Open items

| Item | Severity | Owner | Target | State |
|---|---|---|---|---|
| AUD-06: Windows release binaries are not Authenticode-signed | Medium | owner (SignPath application) | 0.2.1 or 0.3 | open; until then the release notes and docs/audit.html tell users to check SHA256SUMS and `gh attestation verify` |
| USB helper process for the VM window's USB menu (ran outside the VM's sandbox) | Low | owner | 0.4 | **resolved 2026-12-20: option B - no helper.** The VM window attaches/detaches already-shared devices only and prints the manual steps; sharing and installing usbipd-win happen in vslop-manager (not sandboxed) or by hand. See "Host USB devices in vslop-manager" |

| C6 (review of 0.7.0-rc1): nobody is told when a bundled native part (OpenSSL, libtpms, EDK2, WinFsp, drivers) gets a known hole | Medium | owner | 0.8.0 | open; OSV-Scanner over an inventory made from the lock files |
| R5 (review of 0.7.0-rc1): an IPv4 LAN with public addresses is reached with `restrict=internet` | Medium on such networks | feature agent | 0.8.0 | open; with the IPv6 item below: a list of own LAN prefixes |
| IPv6 `restrict=internet`: a LAN that is routed (a site prefix beyond this host's own /64s, not a ULA) is reached as "internet" | Low | feature agent | 0.5 | open; ULAs, this host's /64s and every special range are refused; a list of extra LAN prefixes (`lan6=`) would close it |
| SEC-017: vslop.exe on Windows keeps its integrity level; no sandbox with `-engine hcs` | Info | owner | after 0.7.0 | known limit |

Keep this table current: every open item names its owner and target release.

### Path rule for VM folders (AUD-02, AUD-03, AUD-15, AUD-20)


Found by the 0.2.0 audit, docs/audit/0.2.0/ (AUD-02 in
03_findings_high.md, AUD-03 in 04_findings_medium.md, AUD-15 and AUD-20
in 05_findings_low_info.md). Each was confirmed in the code before the fix.

**The rule since (one design for all four):** what the user names is
trusted - the disk on the command line (`-hda FILE`), vm.cfg's disk lines
(which may be anywhere: a disk imported "in place"), a `.vbox` file given
as the disk, VirtualBox's own `VirtualBox.xml`. What vslop *finds near* an
image - snapshots.cfg, a `.vbox` in the image's folder or the one above,
a VDI header's parent UUID - may only lead to files inside that VM folder
(`dsnap_path_inside()`: relative, no `..`, no drive or stream, and where
the platform can tell - `realpath()`, `GetFinalPathNameByHandle()` - not
out of the folder through a link), or back to a disk the user named.

### AUD-01 - USB/IP: heap use-after-free write in the reply path (hostile USB/IP server)

- **Severity:** High. Found by the 0.2.0 audit, docs/audit/0.2.0/
  (03_findings_high.md). Precondition: `-usbdev` in use; the attacker is
  the USB/IP server (or a man in the middle on its plain TCP connection).
- **What was wrong:** `usb_pass_reply()` (`src/dev/usb_pass.c`) checked a
  RET_SUBMIT under the lock, then let go of the lock and read the IN data
  straight into the transfer's buffer. A server that answers one IN URB
  twice, the first answer while the sender thread is still sending the
  URB, makes the sender complete the URB from the early answer while the
  receiver is still reading the second answer's data; the xHCI then frees
  the buffer (`xa_free()`) and the rest of the data, chosen by the server
  and up to 4 MB, is written into freed heap. (The audit names the
  RET_UNLINK path as the trigger; that path cannot mark a URB early while
  it is being sent, but a duplicate RET_SUBMIT can, with the same result.)
- **Fix (2026-12-19):** the receiver reads IN data into its own 16 KB
  buffer per device and copies each piece into the transfer's buffer
  under the lock, only while the URB's slot still holds the same transfer
  and seqnum, not yet done; the rest of a reply whose transfer is gone is
  read and dropped, so the stream stays in step.
- **Test:** `tests/test_usb_pass.sh` "race" (`race_test()` in
  `tests/test_usb_pass.c`, under ASan): the two answers played step by
  step with `usb_pass_fake_take()`/`usb_pass_fake_sent()`; the old code
  stops with "heap-use-after-free WRITE". The fake server's `dribble`
  fault does it over a socket (data in 16-byte pieces, the guest cancels
  meanwhile, then the same RET_SUBMIT again).
- **Status:** fixed.

### AUD-02 - snapshots.cfg raw-image UUID indirection reads an arbitrary host file into the guest

- **Severity:** High (CWE-22/200). **Component:** `src/disk/disk_vdi.c`
  (`vdi_open_parent()` step 0), `src/disk/disk_snap.c`
  (`dsnap_near_image()`, `dsnap_resolve()`).
- **Description (confirmed):** a differencing VDI's parent UUID was looked
  up in any snapshots.cfg near the image; a matching `raw` line's path,
  absolute or not, was opened as the raw base, checked only by size (and
  modification time, skipped when 0). A shipped folder could make
  `vslop -hda shipped.vdi` give the guest any user-readable host file.
  `tests/test_disk_snap.sh` part 4b reproduced it on the old code (the
  guest read the 8 MB "secret" as its disk).
- **Status: fixed.** (1) `dsnap_parse()` accepts only lists vslop writes:
  an image with a parent is `Snapshots/{its UUID}.vdi` (the name
  `ds_delete_file()` already required, now `dsnap_own_name()`), a raw
  image is one of the `disk` lines. (2) `dsnap_near_image()` returns an
  image only when it is an ancestor of the child (found by the child's own
  UUID) in the list's parent chain - or any listed image while the child
  is being dropped by an interrupted delete, whose header is the truth
  until repair. (3) The file must pass `dsnap_image_allowed()`: inside the
  VM folder, or a base image that is one of vm.cfg's disks
  (`dsnap_trust_disk()`, registered by `-config` and `vslop -snapshot`).
  Otherwise vslop stops with a message naming the file and saying to start
  the VM with `-config vm.cfg`. `-config` also checks the current image it
  substitutes for a vm.cfg disk.
- **Tests:** `tests/test_disk_snap.sh` part 4b: the raw base pointed at a
  file outside (refused by `-hda` and by the operations, the file's mode
  unchanged); an extra raw entry that the child's header names (refused
  at parse); a link in the folder to a file outside (refused); a snapshot
  image path other than `Snapshots/{UUID}.vdi` (refused); and the
  legitimate case: vm.cfg's disk outside the folder - take, write, restore,
  delete merging into it. Part 5 and fuzz target `snaptree` (new seed
  `raw-outside.cfg`; the harness asserts the new invariants on every list
  it accepts).

### AUD-03 - snapshot operations and registry paths open, lock, chmod and merge arbitrary paths

- **Severity:** Medium (CWE-22). **Component:** `src/disk/disk_snap_ops.c`
  (`ds_lock()`, `set_readonly()`, `vdi_merge()` targets), `src/disk/disk_vdi.c`
  (`vdi_vb_path()`, the image reopened for writing).
- **Description (confirmed):** `vslop -snapshot` opened every path in
  snapshots.cfg (absolute ones as they were) for writing, changed their
  read-only attribute and merged into them; a `.vbox` file's locations were
  followed anywhere, also for the image vslop writes.
- **Status: fixed.** `vslop -snapshot` registers vm.cfg's disks as
  trusted and checks every image of the list with `dsnap_image_allowed()`
  before any operation but `list` (`ds_vm_confine()`): nothing is opened,
  locked, merged or has its attributes changed otherwise. Deletion keeps
  its own stricter check. `.vbox` files: a `.vbox` *found* near an image
  (not given by the user) may only name files in its own folder; a
  location outside is skipped with a note and the folder scan takes over.
  A `.vbox` *given* as the disk (`-hda MyVM.vbox`, also from vm.cfg) may
  have parents (read-only, checked by UUID) anywhere, as VirtualBox allows
  for a base disk on another drive, but the image vslop writes (its
  current disk) must be in the `.vbox`'s folder - VirtualBox keeps a VM's
  disk and its Snapshots there - or come from VirtualBox.xml; else vslop
  stops and says to pass that disk itself (`-hda DISK`). An absolute
  location that is inside the folder is fine (the owner's
  `-hda D:\VirtualVM\DEV\DEV.vbox` with its disks beside it keeps working).
  `hds_set_readonly()` itself is unchanged; its callers only reach it with
  allowed paths.
- **Tests:** `tests/test_disk_snap.sh` part 4b (operations refused on a
  list naming a file outside); `tests/test_vdi_chain.py`
  `confinement_tests()`: a given `.vbox` whose written disk is outside its
  folder (refused; the same disk named directly opens), an absolute
  location inside the folder (opens), a link out of the folder (refused),
  a parent on "another drive" through a given `.vbox` (read), and the same
  `.vbox` found next to the image (location not followed).
- **Residual:** a `.vbox` the user gives can still make vslop *read* a VDI
  anywhere whose UUID it names (as VirtualBox would); and a vm.cfg the user
  starts may name any disk - starting someone else's vm.cfg is trusting it.

### AUD-04 - virtio-fs: no per-doorbell work budget (guest -> host DoS under the device lock)

- **Severity:** Medium. **Component:** `src/dev/dev_virtiofs.c`. Found by
  the 0.2.0 audit, docs/audit/0.2.0/ (04_findings_medium.md).
- **Description:** `vfs_notify()` served up to `VFS_QSIZE` (1024) requests
  per doorbell, each synchronously under the device lock, each up to 1 MB
  of READ/WRITE host I/O or a READDIRPLUS with one `fstatat` per entry; a
  READDIR whose offset was not the handle's position rewound the listing
  and walked from entry 0. One MMIO write could drive about 1 GB of host
  disk I/O and millions of syscalls, stalling every vCPU, the window and
  the control port.
- **Status: fixed** (2026-12-19): per doorbell at most `VFS_KICK_BYTES`
  (16 MB) of work (bytes copied in and out, 4 KB per request, 32 bytes per
  directory entry walked past, 512 bytes per READDIRPLUS host lookup) and
  one queue's worth of requests; the batch stops after the request that
  passed it, sets the queue's `more` bit and kicks CPU 0, and `vfs_poll()`
  (a new `machine_poll()` row) carries on in order. A READDIR offset ahead
  of the handle walks forward from where it is (no rewind); either way at
  most `VFS_SEEK_MAX` (1M) entries per request, else EINVAL. Tested:
  `tests/test_virtiofs.sh` (64 READs of 1 MB in one doorbell: at most 17
  served, the rest over several polls, each bounded; forward seek, seek
  limit), fuzz target `virtiofs` calls `vfs_poll()` after every step.
  **Not run on WHP.**

### AUD-05 - virtio-gpu: no per-doorbell byte budget (guest -> host DoS under the device lock)

- **Severity:** Medium. **Component:** `src/dev/dev_virtio_gpu.c`. Found by
  the 0.2.0 audit, docs/audit/0.2.0/ (04_findings_medium.md).
- **Description:** `vgpu_notify()` ran up to 256 commands per doorbell
  under the device lock; each TRANSFER_TO_HOST_2D copies up to a whole
  resource (at most `VGPU_MEM_BUDGET`, 256 MB): up to about 64 GB of
  memcpy for one doorbell. Memory-safe; availability only.
- **Status: fixed** (2026-12-19): per doorbell at most `VGPU_KICK_BYTES`
  (32 MB) of work (bytes copied, the request's length, 4 KB per command)
  and one queue's worth of commands; the rest is continued from
  `vgpu_poll()` (a new `machine_poll()` row, CPU 0 kicked to it), and after
  a snapshot load it looks at both queues once. One transfer is not split,
  so one doorbell is bounded by 32 MB plus one resource. Tested:
  `tests/test_virtio_gpu.sh` (32 transfers of 8 MB in one doorbell: at
  most 5, the rest over several polls, pixels copied), fuzz target
  `virtio_gpu` calls `vgpu_poll()` after every step. **Not run on WHP.**

### AUD-07 - VM library folders were not made private on scan or start

- **Severity:** Medium. **Component:** vslop-manager (`src/manager_win.c`),
  `vslop start NAME` (`src/vmlib_win.h`), `src/host/win_acl.h`.
- **Description:** a VM's folder was made owner-only only when the manager
  wrote it (create, save, import). A folder that came into the library
  another way (an older manager, a copy) kept the library's inherited
  list; where other users can read or write the library (`D:\VMs`) they
  could read `vm.cfg`'s control token, or write `manager.cfg`'s `extra`
  (e.g. `-share x=C:\Users\owner`) for the VM to run as the owner.
- **Status: fixed** (2026-12-19): the library scan makes every VM folder
  private, once per folder per manager run (`acl_first_look()`); every
  start (`vm_start()`, `vlw_spawn()`) calls `wacl_vm_dir_secure()` first
  and refuses when another user's account owns the folder (an owner can
  always reopen its list) or when its list could not be made private.
  Volumes without access lists (FAT, exFAT) are left alone, as before.
  Not changed: `mgr_extra_ok()` still refuses only `-config`/`-create` in
  `extra` (the owner uses it for any option); with the folder private no
  other user can write it. A folder that was writable before the first
  scan may already hold what another user wrote. Tests: the manager's
  `--selftest` (section 13: a folder with the library's list made private
  by a scan, a start refused when it cannot be; the list itself checked
  only on Windows, Wine 6 keeps none).

### AUD-08 - virtio-net: transmit budget per kick about 16 times the e1000e's

- **Severity:** Low. **Component:** `src/dev/dev_virtio_net.c`. Found by
  the 0.2.0 audit, docs/audit/0.2.0/ (05_findings_low_info.md).
- **Description:** one transmit kick ran up to `VNET_TX_PASSES` (4) passes
  of 256 packets, each up to 64 KB: about 64 MB copied and handed to the
  NAT under the lock, against the e1000e's `E1K_TX_WORK_MAX` of 4 MB.
- **Status: fixed** (2026-12-19): also at most `VNET_TX_WORK_MAX` (4 MB,
  bytes copied in plus bytes handed to the NAT) per `vnet_tx_run()`; the
  rest stays queued with kicks off, `tx_more` set and CPU 0 kicked, and
  `vnet_poll()` (`net_poll()`) continues, as the e1000e does. Tested:
  `tests/test_virtio_net.sh` (a full ring of 60 KB TSO packets in one
  kick: at most 4 MB + one packet, the rest over several polls, every byte
  once), `make bench` (`build/bench_net -virtio`) unchanged. **Not run on
  WHP.**

### AUD-09 - `-serial tcp:` on a non-loopback address without a token was only a warning

- **Severity:** Low. **Component:** `src/ctl/serial_tcp.c` (`stcp_parse_opt`). Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** the option is refused at parse time unless it is loopback or has `,token=`, exactly as `vnc_parse_opt` does for `-vnc`. Test: tests/test_control.c (non-loopback and LAN addresses without a token refused; with a token accepted; loopback without one still fine).

### AUD-10 - passwordless VNC on loopback is reachable cross-VM when another VM runs `,host`

- **Severity:** Low. **Component:** `src/ctl/vnc.c` (`vnc_start`, new `vnc_pw_required()`). Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** with `-net user,host` a passwordless `-vnc` is refused at start (10.0.2.2 = host 127.0.0.1 would give the guest the keyboard/screen); a passwordless loopback listener now prints a warning. docs/USAGE.md documents that any `,host` VM reaches loopback services. Test: tests/test_vnc.c `vnc_pw_required()` cases.

### AUD-11 - control listener: one session, 10 s unauthenticated window, no per-source rate limit

- **Severity:** Low. **Component:** `src/ctl/control.c` (`ctl_server`, `ctl_feed`), new `host_peer_addr()` in `src/host/host_posix.c`/`host_win.c`. Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** on a non-loopback TCP listener the unauthenticated window is 3 s (10 s on loopback), at most 64 unauthenticated connections per 60 s, and 8 wrong tokens from one source in 60 s block that source for 60 s. The token stays 128-bit random, constant-time compared. Tests: tests/test_control.c `test_ratelimit()`; tests/test_control_net.sh still passes over real sockets.

### AUD-12 - `vslop_ctl.py gdb-proxy` accepted any host string starting with `127.`

- **Severity:** Low. **Component:** `tools/vslop_ctl.py` (`gdb_proxy`). Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** the relay port (no token by design) now takes a literal IP only and requires `ipaddress.ip_address(h).is_loopback`; names like `127.evil.com` are refused before any bind. Test: tests/test_gdb.sh runs the refusal cases (old code reached bind() with `127.evil.com`, verified).

### AUD-13 - `host_save_file()` wrote through a predictable `NAME.new`, following symlinks/reparse points

- **Severity:** Low. **Component:** `src/vslop_kvm.c` and `src/vslop.c` (`host_save_file`; SEC-013's open item). Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** the temp file now has a random suffix and is created `O_CREAT|O_EXCL|O_NOFOLLOW` (POSIX) or `CREATE_NEW` + `FILE_FLAG_OPEN_REPARSE_POINT` (Windows), then renamed over the target - the same discipline `vlp_spawn`/`rec_create` already had. Test: tests/test_tpm.sh plants `state.new -> victim`, runs vslop -tpm on KVM, and asserts the symlink and victim are untouched (old code failed this run).

### AUD-14 - `-m` unbounded: `mb << 20` wraps near 2^44 MB

- **Severity:** Low. **Component:** `src/core/options.c` (`opt_m`), `src/core/base.c` (`ram_set_mb`). Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** `opt_m` refuses `-m` above `RAM_MB_MAX` (2^24 MB = 16 TiB); `ram_set_mb` clamps at the same bound so `mb << 20` cannot wrap. Test: tests/test_options.c (`-m 16777217`, 2^44 MB and strtoull overflow die; 16 TiB still accepted and split low/high without wrap).

### AUD-15 - .vbox import uses an attacker-named location as the read-write disk

- **Severity:** Low. **Component:** `src/manager_core.h`
  (`mgr_vbox_parse()`), `src/manager_win.c` (import dialog).
- **Description (confirmed):** absolute and UNC `location`s (and `..`)
  became the imported VM's disks unchanged.
- **Status: fixed.** `vbox_outside()` marks every medium outside the
  `.vbox`'s folder (absolute, UNC or `/` and not under the folder, or a
  `..` part). Such hard disks are listed in "Not imported, or imported
  differently", marked `[OUTSIDE the VM's folder]` in the import dialog's
  summary (CDs too), and OK then asks "Use them?" (No by default) before
  the import uses them, in place or copied. A real VirtualBox VM with a
  disk on another drive imports after that one question. A current disk
  with snapshots outside the folder gets a note that vslop will not start
  it from the `.vbox` (AUD-03). Not covered: shared folders' `hostPath`
  (shown in the summary as before, not asked about), and links inside the
  `.vbox`'s folder (the manager checks the text; vslop checks links when
  it opens a `.vbox` itself).
- **Tests:** `tests/test_manager.c` (the flags on the sample VM - its
  `D:\data.vdi` counted, its CD marked - and `vbox_outside()` on relative,
  `..`, absolute inside/outside, case, UNC and prefix-trick paths). The
  dialog's question itself was compiled (MinGW) but not run: the selftest's
  import has no disk outside its folder, so it never asks.

### AUD-16 - manager's TCP control fallback sent the token to any listener

- **Severity:** Low. **Component:** `src/manager_win.c` (`vm_reset`),
  `src/manager_service_win.h` (`ctl_shutdown`).
- **Description:** for a VM an older manager started (no control pipe)
  Reset and Shut down connected to 127.0.0.1:PORT and sent the token at
  once; another local user listening on that port while the VM was not
  got the token. vslop sends nothing before the token, so no greeting can
  be checked first.
- **Status: fixed** (2026-12-19): `ctl_tcp_cmd()` sends the token only
  when every listener 127.0.0.1:PORT reaches (on 127.0.0.1 or 0.0.0.0)
  belongs to the VM's own process (`GetExtendedTcpTable`, the pid the
  manager started or found in `running.pid`), checked with the connection
  open, and then wants vslop's exact greeting back before the command.
  The token is not re-made per start: it is the owner's (Settings shows
  and accepts it for their own clients). The manager's own VMs use
  `-control pipe:` as before. Tests: `--selftest` section 14 (a stand-in
  port: refused for another pid with nothing sent, accepted for its own,
  a bare `OK` refused).

### AUD-17 - USB/IP: a stale reply completes another URB; attach races

- **Severity:** Low. Found by the 0.2.0 audit, docs/audit/0.2.0/
  (05_findings_low_info.md).
- **What was wrong:** after reading a reply's data, `usb_pass_reply()`
  completed whatever was in the URB's slot by then, which could be a new
  transfer that took the slot meanwhile (a wrong result, clamped to its
  length; no overflow). During an attach the slot was marked `PS_UP` with
  no threads; when the sender thread could not start, the failed attach
  marked the slot free while the receiver thread still ran, so a new
  attach could take it and the old receiver then close the new socket
  (a double close, host descriptor confusion).
- **Fix (2026-12-19):** the slot is checked again after re-locking (same
  state, seqnum and transfer), else the reply completes nothing. A new
  state `PS_ATTACHING` holds the slot while the import runs: `stat` says
  "attaching", a second attach and a detach are refused; when a thread
  of the connection was started, that thread alone cleans up (the
  attach's error path no longer touches the slot), and `pass_connect()`
  clears `p->sock` under the lock.
- **Test:** `race_test()` checks the stale reply leaves the new transfer
  alone; the fake server's `slowimport` fault holds an attach open while
  `stat`, a second attach and a detach are tried.
- **Status:** fixed. The thread-start failure itself has no test (it
  needs a failing `host_thread()`).

### AUD-18 - `vslop -snapshot VM list` printed cfg-controlled names/notes with UTF-8 C1 controls unfiltered

- **Severity:** Low. **Component:** `src/disk/disk_snap_ops.c` (the printing lines in `ds_list_one` and the delete message). Found by the 0.2.0 audit (docs/audit/0.2.0/); same class as SEC-010.
- **Fix:** those strings now go through `term_filter()` (core/term_filter.c) before printing. Test: tests/test_disk_snap.sh takes a snapshot whose note contains U+009B (C2 9B) and asserts the list output has neither the C1 bytes nor lost text (old code printed the raw bytes).

### AUD-19 - `vslop_mgr.py` `resolve()` re-resolved the path after the containment check (TOCTOU)

- **Severity:** Low. **Component:** `tools/vslop_mgr.py` (`resolve`). Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** returns `real` (the `norm()` result that was checked against the allowed roots) instead of a second `os.path.realpath(p)`. Test: tests/test_mgr.py makes a second resolution of the same path report an escaping path; old code returned it (2 resolutions), fixed code returns the checked path (1).

### AUD-20 (part) - service.grants parsed leniently, left behind on failure

- **Severity:** Low. **Component:** `src/manager_service_win.h`,
  `src/manager_core.h` (`mgr_grants_parse`).
- **Status: fixed** (2026-12-19): removal reads `service.grants` strictly
  (complete lines, `W|R D|F` and an absolute path without control
  characters, at most 32); a damaged file is not used line by line, the
  grants of the VM's current settings are taken back instead and the
  owner is told. Installing writes the file before granting anything
  (a failure to write it aborts) and deletes it when it rolls back.
  Tests: `tests/test_manager.c` (good and bad files), `--selftest`
  section 9 (removal plan from a damaged file). The other parts of AUD-20
  (EDK2 pin, `.vbox` scan bytes) are not covered here.

### AUD-20 (part) - EDK2 pinned by a mutable tag; .vbox bytes read by the folder scan

- **Severity:** Low. **Component:** `tools/build_ovmf.sh`,
  `src/disk/disk_vdi.c` (`vdi_vbox_one()`).
- **Status: fixed** (the two parts given to this fix; the `service.grants`
  part is separate). `tools/build_ovmf.sh` pins `edk2-stable202411` to
  commit `0f3867fa6ef0553e26c42f7d71ff6bdb98429742` (from `git ls-remote`,
  2026-12-19) and refuses to build when the clone is elsewhere; another
  `EDK2_TAG` needs its `EDK2_COMMIT`. Submodules are pinned by EDK2's tree
  at that commit. The search for a `.vbox` near an image now stops after
  64 MB of `.vbox` files (each one was already capped at 16 MB), with a
  note. Test: `tests/test_vdi_chain.py` (six sparse 15 MB `.vbox` files:
  the search stops, the chain is still found by the scan). The script
  change was checked with `sh -n` only (not run: it downloads EDK2).

### AUD-21 - VNC DES challenge fell back to clock-derived bytes when the OS RNG failed

- **Severity:** Info. **Component:** `src/ctl/vnc.c` (handshake, `VS_SECTYPE`). Found by the 0.2.0 audit (docs/audit/0.2.0/).
- **Fix:** `host_random()` failure now closes the connection (`vnc_close`) instead of using `host_ns()` bytes. Test: tests/test_vnc.c with `stub_random_fail` in tests/control_stub.h: closed, no challenge sent.

### AUD-22 - the port-0xE0 BIOS trap was accepted from any guest mode, even under `-bios`/`-kernel`

- **Severity:** Info. **Component:** `src/vslop_kvm.c` and `src/vslop.c` (I/O-exit handlers), shared check in `src/core/machine.c`. Found by the 0.2.0 audit (docs/audit/0.2.0/). Contained by the `gpa_*` checks, but kept ~700 lines of legacy BIOS in a modern guest's reach.
- **Fix:** both platforms now ask `machine_bios_trap_ok(cr0, cs_base)` (built-in BIOS only, real mode only, CS base F000h) before calling `bios_trap()`. Tests: tests/test_control.c `test_bios_trap_gate()` (PE set / -bios / -kernel / wrong CS base all refuse); tests/test_bootdemo.sh under KVM still boots (built-in BIOS, real mode).

### AUD-23 - sandbox: Landlock paths silently capped at 48, folder-wide rights, bind() left open

- **Severity:** Info. **Component:** `src/core/sandbox.c`,
  `src/host/sandbox_posix.c`, `src/host/host_posix.c`. Found by the
  0.2.0 audit, docs/audit/0.2.0/ (05_findings_low_info.md).
- **What was wrong:** `sandbox_add()` kept at most 48 paths and dropped
  the rest with a status note (a needed path then failed only when used);
  the rules for `-tpm`/`-bios-vars` gave read access to every file in
  their folder; `bind()` was on the seccomp allow-list (for
  `host_addr_is_local()`), so on Landlock ABI < 4 an escaped guest could
  bind a TCP port (and a UDP one on any ABI). `listen()` was already
  refused, so no new listener could accept connections.
- **Fix (2026-12-19):** (1) the path list grows as needed; vslop stops
  (`die()`) if it cannot - fail closed, never a silent drop. (2) Rules:
  the `-tpm`/`-bios-vars` folder gets write/make/remove only, no read
  (both files are read at start-up; Landlock cannot name a file that
  does not exist yet, and the save makes a new file and renames it, so
  it stays a folder rule); `-audio wav:FILE`'s folder rule is gone (the
  file is opened before the rules apply). Paths that are files already
  got file rights only (`/etc/resolv.conf`, `/etc/localtime`,
  `/dev/urandom`); the other folder rules (`-share`, `-snapdir`, capture
  folder, `-screenshot`, the agent folder) are for files made at run
  time and stay folders. (3) `bind()` is off the allow-list on every
  ABI: no listener is made after start-up (`-control`, `-serial
  tcp:/pipe:`, `-vnc` listen before; the gdb stub uses the control port;
  the agent is virtio-serial; the NAT has no host forwarding), and
  `host_addr_is_local()` now connects a UDP socket and compares its
  source address (the local routing table gives a local address itself
  as the source); `-net user,nohost`'s behaviour is unchanged, except
  that with `net.ipv4.ip_nonlocal_bind=1` it no longer treats every
  address as local.
- **Tests:** `tests/test_sandbox.c` (300 paths kept, no stop; the folder
  rule without read), `tests/test_sandbox.sh` (`VSLOP_DEBUG=escapetest,
  escapebind` on a KVM guest: `bind()` stops vslop with exit 159; the
  `-tpm` file and snapshots still written), `tests/test_nohost.c` (every
  up interface address local, TEST-NET and 8.8.8.8 not). Landlock ABI < 4
  itself was not run (this kernel has ABI 4); the seccomp rule does not
  depend on the ABI.
- **Status:** fixed.

### AUD-24 - NAT: segments counted as sent without a guest MAC; any source address accepted

- **Severity:** Info. **Component:** `src/net/net_user.c`. Found by the
  0.2.0 audit, docs/audit/0.2.0/ (05_findings_low_info.md).
- **What was wrong:** `nu_ip_out()` returned "sent" when it dropped a
  frame because the guest's MAC was not known yet, so a TCP segment was
  counted as sent (`snd_nxt` moved on) and only a retransmit timeout
  brought it back. UDP, ICMP and DHCP were served from any source
  address the guest wrote (TCP was already limited to 10.0.2.15). The
  source was not used for anything - replies go to 10.0.2.15 - so this
  was a consistency gap, not a leak.
- **Fix (2026-12-19):** `nu_ip_out()` (and the DHCP broadcast) return 0
  without a MAC: the segment stays unsent and goes as soon as the guest's
  next frame names its MAC. UDP and ICMP are taken only from the address
  the NAT hands out (10.0.2.15, 10.0.3.15... per card), and from 0.0.0.0
  only for DHCP (UDP port 67). docs/USAGE.md documents only the DHCP
  address; a guest with another static address already had no TCP.
- **Tests:** `tests/test_nat_persist.c` (MAC forgotten mid-download, the
  guest's ACK from a group-bit MAC: no segment counted as sent, data
  flows at once when the MAC is back; the old code fails three checks),
  `tests/test_nohost.c` (UDP, DNS, ping and TCP from 10.0.2.99,
  192.168.1.5 and 0.0.0.0 reach nothing; from 10.0.2.15 they do).
- **Status:** fixed.

### AUD-25 - VDI: native-endian in-place writes, partial reopen check; local sockets left behind

- **Severity:** Info. **Component:** `src/disk/disk_vdi.c`,
  `src/disk/vdi_diff.c`, `src/host/host_posix.c`. Found by the 0.2.0
  audit, docs/audit/0.2.0/ (05_findings_low_info.md).
- **What was wrong:** header fields (`nalloc` at 0x184) and block-map
  entries were written, and the block map read, in the host's byte order
  (the format is little-endian; harmless on the x86-64 hosts vslop runs
  on, wrong on a big-endian one). Reopening an image for writing compared
  the UUIDs, `nalloc`, size and type with the checked header, not the
  offsets, block size or extra data the block map was checked against.
  Only the first 4 local sockets (`pipe:`) were noted for removal at exit.
- **Fix (2026-12-19):** `vdi_pwrite32()`/`vdi_put32()`/`vdi_get32()` and
  `vdi_map_swap()` (`src/disk/disk_vdi.h`) for every header field and map
  entry, in vslop and in the snapshot merge (`vdi_diff.c`). The reopen
  compares every header field `vdi_hdr()` reads (the whole `VdiHdr`).
  The socket list grows as needed; a listener whose path cannot be noted
  is refused with a message.
- **Tests:** `tests/test_vdi.sh` (the helpers' byte order; a header with
  `off_data` or `extra` changed between the check and the reopen is
  refused - the old check let the `extra` change through; qemu-img still
  checks and reads every written image), `tests/test_nohost.sh` (9 local
  sockets made, none left after exit). A big-endian host was not
  available: the byte-order part is checked by the helper test only.
- **Status:** fixed.

### CQL-35 - guest agent: `--clip file:` wrote the host's clipboard through a fixed `.tmp` name with the default mode

- **Severity:** Low. **Component:** `tools/guest-agent/vslop-agent.c`
  (Linux guest side). Found by GitHub CodeQL (alert 35,
  `cpp/world-writable-file-creation`), triaged in
  docs/audit/0.2.0/codeql-triage.md.
- **What was wrong:** with the `file:PATH` clipboard backend (meant for
  tests) the agent wrote the host's clipboard text to `PATH.tmp` with
  `fopen("wb")`: mode 0666 less the umask (usually readable by every
  guest user), and it followed a link or wrote into a file another guest
  user had put at that name beforehand (in `/tmp`, say).
- **Fix (2026-12-19):** the `.tmp` file is removed and created new with
  `O_CREAT | O_EXCL | O_NOFOLLOW`, mode 0600; the rename keeps that mode.
- **Tests:** `tests/test_agent_linux.py` checks that the guest's clipboard
  file is `-rw-------` after the host set it (KVM; passes with the fix.
  The old code would leave it `-rw-r--r--` under the usual umask 022: not
  run against the old code).
- **Status:** fixed.

### CQL-63 - disk snapshots: read-only flag set by name after a separate stat (TOCTOU)

- **Severity:** Info. **Component:** `src/host/host_posix.c`
  (`hds_set_readonly()`). Found by GitHub CodeQL (alert 63,
  `cpp/toctou-race-condition`), triaged in
  docs/audit/0.2.0/codeql-triage.md.
- **What was wrong:** the image's mode was read with `stat()` and changed
  with `chmod()` on the name: a name swapped in between (only possible
  for someone who can write the VM's folder) would get the other file's
  mode bits, through a link too.
- **Fix (2026-12-19):** one `open()`, then `fstat()` and `fchmod()` on that
  descriptor.
- **Tests:** `tests/test_disk_snap.sh` (`vslop -snapshot`: frozen bases
  kept read-only and unwritten) and `tests/test_disk_snap_linux.sh` take,
  restore and delete snapshots through it (behaviour unchanged);
  the race itself is not reproducible in a test.
- **Status:** fixed.
