# Module map: one `.c` + `.h` per module

Moved unchanged out of AGENTS.md on 2027-01-02. First the modules by folder, then the
main files with their tests. Look up your module (`grep -n 'dev_nvme' docs/MODULES.md`);
nobody needs all of it. New files are added here.

Parallel agents: find your module here, change its `.c`, and its `.h`
only if another module needs the new interface. docs/CODING.md 1.3b
lists what adding a device touches.

| Folder | Modules |
|---|---|
| `src/core/` | `vm_crash` (the "crashed" state, `-on-crash`), `base` (helpers, RAM globals, `VSLOP_DEBUG` switches, platform contract `host_*`/`hv_*`), `log` (`vlog()`, `log_once()`: vslop's messages, `VSLOP_LOG`), `boot_trace` (`VSLOP_DEBUG=boot`: a boot's milestones until the OS takes its disk), `guest_mem` (the only guest-physical -> host pointer code; ring-field accessors `gpa_ld16`/`gm_ld32`), `bus` (port + MMIO ranges), `machine` (the device table `machine_devs[]`: register, reset, poll, exit-save; `machine_reset()`, BIOS dispatch, `machine_poll()`), `linux_boot` (`-kernel`), `kbd_layout` (`-kbd`, typing text, `i8042_register()`), `input` (where host keys and the pointer go: virtio-input, USB or PS/2), `profile` (`-profile secure`, `-virtio-input`), `term_filter`, `vslop_config` (`-config`), `fw_bundled.h` (`bundled:NAME`, the firmware that comes with vslop; header-only, also the manager's), `options` (the command line, both programs: `opts_parse()`, one table with the help text), `json_w` (a bounded JSON writer), `engine` (what each engine can do: the capability table the VM window, control port and manager ask; docs/ENGINES.md), `hcs_doc` (`-engine hcs`: the option policy, the disk plan, the HCS documents), `uefi_vars` (a VM's UEFI variable store: the .vmgs backend, MokList from the host), `sign_key` (module signing key providers: "file", "tpm"), `modsign` (a module signature's PKCS#7), `mem_pages` (`-mem-pages`: the decision, sizes, `stat` line, explanations; the allocation is the platform's), `capture` (`-record`, `-capture-dir`, the capture folder), `snap_fmt` + `vslop_snap` + `vslop_snap_dev` (snapshot format, CPU section, save/load driver; device sections in `snap_sects[]`), `fd_budget` (host descriptors shared by virtio-fs and the NAT), `cpu_topo.h`/`cpu_pmu.h`/`cpu_timer.h`/`cpu_nested.h` (CPUID/MSR policy, header-only; `cpu_hyperv.h` too, included by the platform files themselves), `vslop_core.h` (includes every interface) |
| `src/bios/` | built-in BIOS: `regs` (real-mode registers, interrupt injection), `bios_video` (INT 10h, CRTC), `bios_kbd` (INT 09h/16h), `bios_mouse`, `bios_disk` (drives, INT 13h, El Torito), `bios_boot`, `bios_fast.S` |
| `src/dev/` | one device each: `pic_pit` (PIC, PIT, port 61h), `cmos`, `i8042`, `uart` (COM1), `dev_pci`, `dev_ata`, `dev_ahci`, `dev_pm`, `dev_ioapic`, `dev_acpi`, `dev_smbios`, `dev_fwcfg`, `dev_fw` + `dev_pflash` (`-bios`, `-bios-vars`), `dev_vga`, `dev_display` (pixels for every display), `dev_e1000e`, `dev_virtio` (transport) + `dev_virtio_net` / `dev_virtio_blk` (`-hd-bus virtio`) / `dev_virtio_gpu` / `dev_virtiofs` / `dev_virtio_serial` / `dev_virtio_input` / `dev_virtio_rng` (`-rng`), `dev_xhci` + `usb_hid` + `usb_pass` (host USB devices over USB/IP), `dev_tpm` (+ `tpm_ppi.asl`), `dev_hda` (HD Audio, `-audio`) |
| `src/net/` | `net_user` (the NAT behind either card), `net_nohost` (where the guest may go: `,host`, `restrict=`), `net_ip6` (IPv6 in the NAT: packet checks, NDP, Router Advertisements; `ipv6=`), `net_dns` (the NAT's own DNS answers, `restrict=isolated`), `net_dnsctl` + `net_dnshosts` + `net_dnslog` (DNS control: `dns-hosts=`, sinkhole, `redirect=`, `dns-log`), `net_pcap` (packet capture, `capture=`), `net_inet` + `net_inet_proto` + `net_seal` (internal networks: `internal=NAME`, the switch between vslops, its datagram format, ChaCha20-Poly1305), `net_bridge` (bridged cards: `bridge,ifname=`, a host TAP adapter; the platform part `host_bridge`), `net_rate` (bandwidth limits per card: `rate=`), `net_link` (each card's cable in or out: Devices > Network cable, `nic N link`, `link=off`; 0.7.0), `usbip` (the USB/IP protocol, client side) |
| `src/disk/` | `disk_vdi`, `disk_vbox` (VirtualBox images and `.vbox`), `disk_guard` (write failures -> pause, `-werror`, `-disk-reserve`, `-compact`), `drives` (`-drive`: extra disks and CDs, where each one goes), `disk_snap` + `disk_snap_ops` (disk snapshots: snapshots.cfg, `vslop -snapshot`), `vdi_diff` (differencing VDIs, merge), `disk_copy` (`vslop clone`'s and import's image writer), `vhd_write` (a dynamic VHD from a reader: `-engine hcs`), `disk_vhd` (VHD fixed and dynamic read and written in place by the native engine: one disk file for both engines), `disk_vhdx` + `disk_vhdx_host` (VHDX the same: the format with its log replay, and its glue on a Disk; docs/DISK_FORMATS.md), `disk_resize` (`vslop -resize`) + `disk_grow` (the same on an image a running machine has open), `vmgs` (Hyper-V guest state files v1/v3: UEFI variables, in-place crash-safe writes), `ova` + `ovf` + `xml_lite` + `img_read` + `inflate` (`vslop import`: OVA/OVF appliances), `ova_export` + `ovf_write` + `vmdk_write` + `deflate` (`vslop export`) |
| `src/ctl/` | `control` (control port), `ctl_options` (`-control`/`-serial` for the option table), `gdbstub`, `serial_tcp`, `agent` + `agent_proto` (guest agent, `-agent`) + `agent_stream` (its transport over a connected stream: the Hyper-V socket of `-engine hcs`), `sign_svc` (`-engine hcs`: the module signing service for a Linux guest's DKMS, port 50127), `vnc` (`-vnc`: RFB server, its own DES), `vmlib` (`vslop list|start|stop|clone|import...` on the manager's library), `hcs_ctl` (the control port's commands with `-engine hcs`) |
| `src/host/` | host contract per OS: `host_posix.c`/`host_win.c` (sockets, threads, random), `host_fs_posix.c`/`host_fs_win.c` (`-share`'s file system), `host_audio.c` (`-audio`'s sinks: WAV, ALSA, waveOut), `host_record` + `rec_avi` / `rec_mf_win` + `jpeg_enc` (screenshots, recording), `hcs_win` + `hcs_view_win` + `hcs_cert_win` + `agent_hvsock_win` + `hcs_audio_win` + `wasapi_out_win` (`-engine hcs`: the run, its window, `-hcs-cert`, the guest agent's Hyper-V socket, a Windows guest's sound and microphone; docs/HCS_ENGINE.md), `sign_key_file_win` + `sign_key_tpm_win` (the "file" module signing key: CryptoAPI, DPAPI; the "tpm" one: NCrypt in the host's TPM), `sign_hvsock_win` (the signing service's Hyper-V socket), `vmgs_seal_win` (a vTPM VM's guest state sealed at rest by the TPM on FAT/exFAT), `uefi_vmgs_file` (MokList into a .vmgs by path) |
| `src/rust/` | the Rust pilot, opt-in only (`make RUST=1`, docs/RUST_PILOT.md): `pflash.rs` replaces `dev_pflash.c` behind the same header; `tests/test_rust_pflash.sh` compares the two. Not in the default build, not merged without the owner's OK |
| `src/` | `plat.h` (lock, atomics, types the platform provides), `vslop.c` (Windows/WHP), `vslop_kvm.c` (Linux/KVM), Windows-only UI headers (`attach*.h`, `service_win.h`, `close_win.h`, `vmwin_win.h`: the menu bar and dialogs; `monwin_win.h`: monitors 2-4's windows; `seam_win.h` + `ui_seamless.h`: seamless mode's window), `ui_sdl.h`, `ui_close.h` (`-close`), `ui_vmwin.h` (the window's commands, host key and title, both windows), `ui_altgr.h` + `altgr_win.h` (AltGr's made-up left Ctrl kept from the guest: the VM window, the `-attach` viewer), `versioninfo.rc` (VERSIONINFO; values from `tools/version_info.sh` / build.bat), the manager (`manager_*`) |

How the build and tests compile these: docs/CODING.md 1.3a.

- `src/core/vslop_core.h` - every machine module's header in one include
  (platform files, tests)
- `src/vslop.c` - Windows platform layer (WHP, window, console), the real
  target
- `src/vslop_kvm.c` - Linux platform layer (KVM, terminal). Interactive, or
  scripted with `-keys`/`-expect`; `-trace` logs every BIOS call
- `src/bios/bios_fast.S` - source of the BIOS calls answered inside the guest with
  no VM exit; its assembled bytes are embedded in `src/core/machine.c` as
  `BIOS_FAST[]`. `-nofast` turns it off
- `tests/bootdemo.img` - 1.44 MB floppy with a tiny test boot sector;
  `tools/make_bootdemo.py` regenerates it
- `tests/test_bootdemo.sh` - boots it under KVM, or under the software
  emulator when there is no `/dev/kvm`
- `tests/test_bios_fast.sh` (+ `bios_fast_test.S`) - checks the embedded
  fast-path bytes match the source and runs them on a real-mode CPU under QEMU
- `tests/test_linux_boot.sh` - boots a real Linux kernel to a shell (needs
  `/dev/kvm` and a static busybox; downloads Alpine's kernel into `build/`
  once); `tests/make_initrd.py` builds its initramfs
- `tests/test_iso_boot.sh` - boots Alpine's ISO through the BIOS to a login
  and a shell (CI only, see above; downloads 64 MB into `build/`)
- `tests/test_pic_pit.py`, `test_cmos.py`, `test_i8042.py`, `test_uart.py` -
  Python models of device logic. They check the design is self-consistent;
  they do not run the C code
- `src/dev/dev_display.c` - the screen as pixels for every display (text,
  mode 13h, framebuffer) and screenshots; `src/dev/font_vga16.h` its font,
  generated by `tools/make_font.py` (do not edit by hand)
- `src/ui_sdl.h` - the Linux build's SDL2 window (`-display sdl`), included
  by `vslop_kvm.c` when built with `HAVE_SDL2`; `tests/test_display.sh` +
  `tests/test_display.c` test both without a hypervisor
- `src/disk/disk_guard.c` - what happens when the host refuses a disk
  write (hold + pause + retry), the free-space floor, `-compact`;
  `tests/test_disk_guard.sh` (+ `.c`; `tests/stub_host_disk.h` is the
  disk part of the host contract for test stubs),
  `tests/test_disk_safety_linux.sh` (TRIM and a full drive with a real
  guest on KVM)
- `src/ui_close.h` - `-close` (what the window's X does), shared;
  `src/close_win.h` - the Windows close dialog and notification-area icon;
  `tests/test_close.sh` (+ `test_close.c`, `test_close_win.c` under Wine)
- `src/disk/ova.c` (+ `.h`) - `vslop import`'s file work (0.7.0): the `.ova`
  tar index (links, folders, paths refused), the `.mf` manifest's
  SHA-1/256/512 digests checked before anything is written, gzip and
  chunked files, each disk converted into a VDI through `disk_copy`'s writer
  in a temporary folder; `ovf.c` the descriptor (VirtualBox/VMware
  extensions) into `OvfVm`, on `xml_lite.c` (strict XML: no DTD or
  entities, bounded); `img_read.c` the image formats (streamOptimized and
  sparse VMDK, VHD, VDI, raw; holes known); `inflate.c` deflate/zlib/gzip
  (adapted in part from puff.c: README "The deflate decoder"). Planned in
  `src/ctl/vmlib.c` (`vl_import()`: names, vm.cfg); the manager's Import >
  Appliance in `src/manager_ova_win.h`. `tests/test_ova.sh` (+ `test_ova.c`,
  `make_ova.py`), fuzz `inflate ovf img ova`
- `src/disk/disk_vhd.c` - VHD images (fixed, dynamic) read and written in
  place by the native engine (0.7.0): disk_open() tries it after the VDI
  reader; its header checks, crash-safe block order and refusals are in
  disk_vhd.h. `tests/test_vhd.sh` (+ `.c`: hostile headers, crash points,
  qemu-img round trips), `tests/test_vhd_linux.sh` (a guest on KVM), fuzz
  `vhd`
- `src/disk/disk_vhdx.c` (+ `disk_vhdx_host.c`) - VHDX images read and
  written in place by the native engine (0.7.0): disk_open() tries it
  after the VDI reader, before the VHD one; the format, log replay, bounds
  and crash order are in disk_vhdx.h, the formats overview and the Phase 2
  plan (differencing disks) in docs/DISK_FORMATS.md. `tests/test_vhdx.sh`
  (+ `.c`), `tests/test_vhdx_linux.sh`, fuzz `vhdx`
- `src/disk/ova_export.c` (+ `.h`) - `vslop export` (0.7.0): each disk read
  as the VM sees it now through `disk_copy`'s `dcopy_src_*` (snapshot
  chains' current state), written into a temporary `.ova` (ustar: the
  descriptor, the SHA-256 manifest filled in last, the disks) renamed at
  the end; `ovf_write.c` the OVF 1.0 descriptor from an `OvfVm` (every
  string XML-escaped); `vmdk_write.c` streamOptimized VMDK (64 KB grains,
  zero grains and empty grain tables left out); `deflate.c` the zlib
  encoder (fixed Huffman, stored for incompressible data). Planned in
  `src/ctl/vmlib.c` (`vl_export()`: the VM's settings, notes, conversion
  commands); the manager's Export... in `src/manager_ovx_win.h`.
  `tests/test_ova.sh` (+ `test_ova_export.c`), fuzz `deflate`
- `src/disk/disk_vdi.c`, `src/disk/disk_vbox.c` - VirtualBox `.vdi` images and
  snapshot chains, and the `.vbox` machine file reader; `tests/test_vdi.sh`
  (against qemu-img) and `tests/test_vdi_chain.sh` (+ `test_vdi_chain.py`,
  which writes VMs with snapshots and reads them with its own reader)
- `src/core/guest_mem.h` - the only code that turns guest-physical addresses
  into host pointers (`gpa_ptr`, `gpa_read`, `gpa_fixed`, checked `rd8`...;
  security rule 2); `tests/test_guest_mem.sh` fails on `ram + x` or `ram[x]`
  anywhere else
- `src/dev/dev_tpm.c` - TPM 2.0 (CRB interface over libtpms); `tests/test_tpm.sh`
  + `tests/test_tpm.c` drive it like a guest driver with no hypervisor;
  `src/dev/tpm_file.c` - the state file's plain and encrypted forms
  (`-tpm-protect`), `src/host/tpm_dpapi_win.c` its DPAPI layer;
  `tests/test_tpm_file.sh` (+ `.c`, `tests/stub_tpm_crypt.h`)
- `src/core/cpu_throttle.*` - the CPU limit, changed while the VM runs;
  `src/dev/dev_cpuhp.*` + `acpi_cpuhp_aml.h` - ACPI CPU hot-plug
  (`-max-cpus`); `src/ctl/ctl_cpu.*` - `cpu`, `cpu count`, `cpu limit`;
  docs/CPU_HOTPLUG.md; `tests/test_cpuhp.sh` (+ `.c`)
- `src/ctl/ctl_disk.*` - the hard disks by name and one made larger while
  the guest runs (`disk list`, `disk grow`)
- `src/ctl/control.c` - the control port (`-control`): protocol, session, CPU 0
  requests and pause; platform contract at its top, implemented by
  `src/host/host_posix.c` / `src/host/host_win.c` (listening sockets, thread, random)
  and `ctl_plat_*()` in each platform file. `src/ctl/serial_tcp.c` - COM1 on a
  TCP port (`-serial tcp:`)
- `-engine hcs` (docs/HCS_ENGINE.md): `src/core/hcs_doc.c` (option
  policy, disk plan, HCS documents through `src/core/json_w.c`),
  `src/disk/vhd_write.c` (the VHD conversion), `src/ctl/hcs_ctl.c` (control
  commands, hooked in through `ctl_engine_cmd` in control.c), Windows:
  `src/host/hcs_win.c` (the run), `hcs_view_win.c` (the window),
  `hcs_cert_win.c` (`-hcs-cert`); `tests/test_hcs.sh` (+ `.c`) on Linux;
  the guest state file and module key: `src/disk/vmgs.c`,
  `src/core/uefi_vars.c`, `src/core/sign_key.c`,
  `src/host/uefi_vmgs_file.c`, `src/host/sign_key_file_win.c`,
  `src/host/sign_key_tpm_win.c`;
  `tests/test_vmgs.sh` (+ `test_vmgs.c`, `test_sign_key_win.c`,
  `test_sign_key_tpm_win.c`), fuzz `vmgs` (seeds:
  `tests/fuzz/make_vmgs_seeds.py`); the module signing service:
  `src/ctl/sign_svc.c`, `src/core/modsign.c`, `src/host/sign_hvsock_win.c`,
  the guest's `tools/guest-tools/linux/gpup/vslop-sign-file`;
  `tests/test_sign_svc.sh` (+ `.c`)
- `tests/test_control.sh` (+ `.c`) - the control protocol and serial
  back-pressure on the machine model, no hypervisor; `tests/control_stub.h`
  is its stub platform, shared with `tests/fuzz/fuzz_control.c` and
  `tests/test_control_net.c`; `tests/test_control_net.sh` - real sockets
  end to end with `tools/vslop_ctl.py` (`CONTROL_WINE=1`: the Windows build
  under Wine too); `tests/test_park_wait.sh` (+ `.c`, `.tsan`) - parked
  CPUs sleep on an event: every pause, resume, request, snapshot, debugger
  step, held disk write, reset and quit wakes them (CPU threads on the
  stub platform, plain/ASan/TSan)
- `src/ctl/gdbstub.c` (+ `.h`) - the GDB remote stub, used by
  `control.c`; platform contract (`gdb_plat_get/set/debug/caps`) at its
  top. `tests/test_gdb.sh` (+ `test_gdb.c`, `test_gdb_net.c`) tests it,
  `tests/fuzz/fuzz_gdb.c` fuzzes it
- `src/core/cpu_nested.h` - `-nested`: CPUID VMX/SVM filter and VMX/SVM MSR
  names, shared by both platform files; `tests/test_nested.sh` (+ `.c`);
  `tools/nested_check.sh` runs inside a guest; `tests/nested_svm.S` is
  a tiny SVM hypervisor on a boot floppy for `tests/test_nested_snap_linux.sh`
- `src/core/cpu_hyperv.h` - `-hyperv`: feature names and needs, the WHP
  synthetic feature bank, the Hyper-V CPUID leaves for KVM (header-only);
  `tests/test_hyperv.sh` (+ `.c`), `tests/test_hyperv_linux.sh` (+ `test_hyperv_snap_linux.py`: a snapshot across a cold start);
  `tools/hyperv_bench.ps1` the bench experiment;
  docs/HYPERV_ENLIGHTENMENTS.md research, design and bench steps
- `src/core/mem_pages.c` - `-mem-pages` (large pages for guest RAM;
  the allocation itself is in each platform file); `tests/test_mem_pages.sh`
  (+ `.c`), `tests/test_mem_pages_linux.sh`; `tools/memlat/` - the memory
  latency benchmark (`make memlat`) that shows whether translation costs
- `src/net/net_nohost.c` - `-net user,nohost`, `restrict=`; `tests/test_nohost.sh` (+ `.c`)
- `src/net/net_ip6.c` - IPv6 in the NAT (docs/USAGE.md "IPv6");
  `tests/test_net_ip6.sh` (+ `.c`), `tests/test_net_ip6_linux.sh` (KVM);
  `tests/stub_host_net6.h` - the IPv6 host sockets for test stubs
- `src/net/net_pcap.c`, `src/net/net_dns.c` - packet capture (`capture=`,
  control `capture`) and the NAT's own DNS (`restrict=isolated`);
  `tests/test_net_capture.sh` (+ `.c`), `tests/pcap_check.py` (reads a
  capture), `tests/test_net_restrict_linux.sh` (KVM), fuzz target `dns`
- `src/net/net_dnsctl.c` (options, answer order, `redirect=`, `dns
  reload`), `src/net/net_dnshosts.c` (the hosts file: parser, hash
  table), `src/net/net_dnslog.c` (`dns-log`: lines, rate, writer thread,
  `dns log`) - DNS control (0.4); `tests/test_net_dns.sh` (+ `.c`),
  `tests/test_net_dns_linux.sh` (KVM), fuzz targets `dns`, `dnshosts`
- `src/net/net_inet.c` (switch, members, hellos, `stat`),
  `src/net/net_inet_proto.c` (names, member files, datagrams, the MAC
  table), `src/net/net_seal.c` (ChaCha20-Poly1305) - internal networks
  (0.4); the platform part `host_inet` in `host_posix.c`/`host_win.c`;
  `tests/test_net_inet.sh` (+ `.c`, `test_net_inet_win.c` under Wine,
  `inet_aead_vectors.py`),
  `tests/test_net_inet_linux.sh` (KVM), fuzz target `inet`
- `src/ctl/vmlib.c` (+ `.h`) - `vslop list|show|start|stop|open|snapshot
  NAME` on the manager's library (manager_core.h's parsers and
  `mgr_run_args()`); the OS side in `src/vmlib_win.h` (also the
  double-click that opens vslop-manager.exe) and `src/vmlib_posix.h`;
  `tests/test_vmlib.sh` (+ `.c`)
- `tools/vslop_mgr.py` - host-side instance manager (start/stop vslop
  builds for a client in a guest); `tools/vslop_mgrctl.py` its client;
  `tests/test_mgr.sh` (+ `test_mgr.py`, `mgr_fake_vslop.py`)
- `src/core/vslop_config.c` - `-config FILE` (lexer shared with the manager);
  `tests/test_config.sh` (+ `.c`), fuzz target `config`; the VM folder and
  `vm.cfg` format 2: docs/VM_FORMAT.md
- `src/core/fw_bundled.h` - `bundled:NAME` (`-bios`, `-bios-vars-from`,
  vm.cfg): the firmware that comes with vslop, by name only;
  `tests/test_options.sh`, `tests/test_uefi_flash.sh` (KVM), `test_manager.sh`
- `src/disk/drives.c` - `-drive` (extra disks/CDs on AHCI, IDE, virtio-blk);
  `tests/test_drives_linux.sh` (also `-nic`: two cards, two NATs)
- `src/ctl/vnc.c` - `-vnc` (RFB server); `tests/test_vnc.sh` (+ `.c`),
  `tests/test_vnc_linux.sh` (+ `.py`, a minimal viewer), fuzz target `vnc`
- `tools/make_icon.py` - draws `src/vslop.ico` and the site's favicon
- `src/manager_win.c`, `src/manager_core.h`, `src/manager_ui_win.h`
  (drawn icons, toolbar, details pane, Settings pages and their small
  dialogs), `src/manager_snap_win.h` (the Snapshots window), `src/manager_job_win.h` (vslop -create/-resize off the UI thread: progress window, Cancel; 0.6.1), `src/manager_ova_win.h` (Import > Appliance: `vslop import --dry-run`'s summary, then the import with progress and Cancel; 0.7.0), `src/manager_engine.h` + `src/manager_hcs_win.h` (Settings > Engine, the HCS engine: greying from `engine_caps()`, one elevation prompt for a GPU partition, the disk's VHD conversion, `-hcs-cert`; 0.7.0), `src/manager_ovx_win.h` (Export as appliance: Save As, `vslop export --dry-run`'s summary with conversion commands, the export with progress and Cancel; 0.7.0), `src/manager.rc`, `src/manager_res.h`, `src/manager.manifest`
  - `vslop-manager.exe`, the VM manager window (Windows);
  `tests/test_manager.sh` (+ `test_manager.c`, `test_mgr_child.c`;
  `--selftest` under Wine, pictures into `build/manager-shots/`);
  `src/manager_import.h` - Import of a vslop command line (split as
  cmd.exe would, checked by `vslop -check-args`, vm.cfg, disk plans);
  `tests/test_import.sh` (+ `test_import.c`, `test_import_chk.c`);
  `src/manager_labels.h` (+ `_win.h`: labels.cfg, the group and tags,
  the list's Group column, order and filter; 0.6), `src/manager_cmdline.h`
  (+ `_win.h`: Show command line..., secrets hidden; 0.6);
  `src/manager_capt.h` (names, folder, sorting; unit-tested in
  `tests/test_manager.c`) + `src/manager_capt_win.h` - the Captures
  window (a VM's screenshots and recordings)
- `src/manager_gtk*.c` (+ `manager_gtk.h`, which lists them) - `vslop-manager`
  for Linux (GTK 3, `make build/vslop-manager`, not in `make all`): the
  Windows manager's windows on the same parsers (manager_core.h ...); it
  runs `vslop start|stop|snapshot|clone ...` as children and the control
  socket for the rest; `tests/test_manager_gtk.sh` (`--selftest` on a
  private Xvfb; skips without GTK or Xvfb)
- `src/dev/dev_virtio.c` - virtio over PCI (transport for virtio devices);
  `src/dev/dev_virtiofs.c` - shared folders (virtio-fs + FUSE server, `-share`),
  host side in `src/host/host_fs_posix.c` / `src/host/host_fs_win.c` (linked into
  both programs and the test stubs: `HOST_FS_*` in `tests/srcs.sh`); `tests/test_virtiofs.sh` (+ `.c`),
  `tests/test_virtiofs_linux.sh` (real Linux driver, needs /dev/kvm),
  `tests/fuzz/fuzz_virtiofs.c`; `src/dev/dev_virtio_gpu.c` - the virtio GPU
  (`-vga virtio`), `tests/test_virtio_gpu.sh` (+ `.c`),
  `tests/test_virtio_gpu_linux.sh`, `tests/test_virtio_gpu_monitors_linux.sh`
  (`-monitors 2`), `tests/fuzz/fuzz_virtio_gpu.c`
- `tools/vslop_serial.py` - waits on a guest's `-serial tcp:` line instead
  of sleeping (presets for Windows SAC and Linux; `vslop_mgrctl.py ...
  serial NAME` for manager instances); `tests/test_serial_wait.sh` (+ `.py`)
- `tools/vslop_ctl.py` - the control port's client (Python 3, standard
  library only); `screen FILE.png` saves the display; `gdb-proxy PORT` /
  `gdb-stdio` connect stock gdb to the GDB stub
- `tools/fetch_libtpms.sh` - libtpms built from pinned upstream source into
  `build/third_party/libtpms` (what `make` links); `tools/build_mingw_tpm.sh`
  - OpenSSL + libtpms + TRE cross-compiled for `vslop.exe` into
  `build/third_party/mingw`; versions and hashes in `tools/third_party.lock`
- `tools/vslop_emu.py` - pure-software interpreter for the boot sector, for
  machines with no hypervisor at all; also renders the site's screenshot
  (`--png`)
- `bench/` - source of `vslbench.img`, the benchmark floppy; results and
  method in `bench/README.md`, screenshots in `bench/results/`
- `tests/test_e1000e.sh` (+ `.c`) - the e1000e's TCP segmentation driven
  through its transmit ring, no hypervisor
- `tests/bench_net.c` - network throughput benchmark (`make bench`): the
  e1000e and NAT driven by a simulated guest over loopback sockets; reports
  MB/s, vslop time, exits, interrupts, frames and syscalls per MB
- `tests/test_net_thread.c` (+ `.sh`) - the NAT's sender thread under load:
  several "vCPU" threads, real sockets, resets, full sockets, a small
  buffer budget; every byte checked; plain, ASan+UBSan and TSan builds
- `Makefile` - Linux-side build, `make test` and `make test-changed`
- `tools/test_changed.py` - `make test-changed`: picks the tests covering
  the changed files (docs/CODING.md 7.4a); `tests/test_select.sh` tests it
- `tests/tidy.sh` + `tests/tidy.py` - a test that passed deletes its disk
  images, saved states and Wine prefix, one that failed keeps them;
  `tests/test_tidy.sh` tests it on made-up files
- `tools/test_shard.py` - runs one of N shares of `make test` (CI's four
  make-test jobs), balanced by `tests/test_times.txt` once that file is
  committed (it is not yet; until then by a guess from each test's name),
  timing every test
- `build.bat` - MSVC (`cl`) or MinGW build on Windows
- `docs/USAGE.md` - the user guide and option reference (moved out of
  README.md on 2026-12-19; README keeps the overview, feature table and
  quick start). New options go there
- `docs/ARCHITECTURE.md`, `docs/ROADMAP.md`, `docs/QUESTIONS.md`,
  `docs/WHP_VERIFY.md` - design, plan, open questions, settled WHP API checks
- `docs/CODING.md` - coding guidelines (target direction) and the
  refactor backlog
- `docs/AGENT_HANDOFF.md` - how the feature agent and the test-bench agent
  share the repository (pushes, "Test on the bench:" notes, bench results)
- `docs/STATE.md` - each feature's state in full (tests, WHP runs, what
  never ran there, history); "Current state" above is its short table
- `docs/BENCH_REPORTS.md` - the test-bench agent's reports on each push;
  open items for the feature agent at its top
- `docs/*.html`, `docs/assets/`, `docs/status.js` - the project website for
  GitHub Pages, published from `docs/` on `bootstrap`:
  https://c0nfund0.github.io/VirtualSlop/. The front pages (`index.html`,
  `benchmarks.html`, `compare.html`, `getting-started.html`, with
  `docs/style.css` and `docs/theme.js`, the light/dark switch; dark by default) are written by hand: keep them short, the
  main features only. Their benchmark figures come from
  `bench/results/amd-7800x3d/`; when those results change, update the
  figures and comparison lines there too. The release number in them
  (hero badge, download buttons) changes with each release. The full
  feature list and roadmap (`roadmap.html`), `progress.html` and the
  older pages (`docs/assets/style.css`) take every status from
  `docs/status.js`; edit that one file when the state changes.
- `.github/workflows/` - `linux-tests.yml`, `windows-build.yml`, `fuzz.yml`,
  `whp-bench.yml` (self-hosted, off until set up), `release.yml` +
  `release-build.yml` + `dev-build.yml` (releases); docs/CI_RUNNER.md.
  `tests/test_fuzz_repro.sh` (+ `tests/fuzz/standalone_main.c`): every
  fuzz target on its reproducers and seeds with gcc + ASan/UBSan, in
  `make test`; `tests/whp_smoke.py` the WHP runner's boot check
- `src/manager_usb.h` (the `usbipd state` parser, `mgr_usb_resolve()`:
  a usb-device line's bus ID), `src/usbipd_win.h` (runs usbipd.exe:
  search, no shell, timeout, size; bind as administrator, winget install,
  the releases page), `src/manager_usb_win.h` (Settings >
  USB devices) - host USB devices chosen in the manager;
  `src/vmwin_usb_win.h` (the VM window's Devices > USB devices: attach/
  detach of shared devices by bus ID plus the manual steps, option B - no
  helper; the sandboxed VM process never runs usbipd), tested by
  `tests/test_vmwin.sh`;
  `tests/test_usbipd_stub.c` (a stand-in usbipd.exe), fuzz target
  `usbipd`
- `src/live_dlg_win.h` (sliders that change a running VM, for the VM window
  and the manager), `src/live_cpu_win.h`, `src/live_mem_win.h`
  (its rows for the CPUs and the memory);
  `tests/test_vmwin.sh`, `tests/test_manager.sh`
- `src/dev/usb_pass.c`, `src/net/usbip.c` - host USB devices over USB/IP
  (`-usbdev`, control port `usb`; docs/USB_PASSTHROUGH.md);
  `tests/test_usb_pass.sh` (+ `.c`, `tests/usbip_fake.py`: a fake USB/IP
  server with fault modes), `tests/test_usb_pass_linux.sh`, fuzz target
  `usbip`
- `src/core/vslop_snap.c` - machine snapshots (`snapshot save/load` on the
  control port, Stage V): format, CPU state, Stage 2 devices;
  `src/core/vslop_snap_dev.c` - the later devices' sections and save-time
  refusals. `tests/test_snapshot.c` (+ `.sh`) round-trips it in memory,
  no hypervisor; `tests/test_snapshot_linux.sh` (+ `.py`, needs /dev/kvm;
  the `.py` also drives a manager instance on WHP) on a live Linux guest;
  fuzz target `snapshot` (`tests/fuzz/fuzz_snapshot.c`)
- `tools/make_guest_tools.py` - builds `build/vslop-tools.iso`, the guest
  tools disc for `-guest-tools`, from the pinned, hash-checked downloads in
  `tools/guest-tools.lock`; the disc's own scripts and READMEs are in
  `tools/guest-tools/` (`windows/install.ps1` checks signatures before
  installing). `--check-updates` only reports. `tests/test_guest_tools.sh`
  checks the second CD drive on AHCI and IDE
- `tools/guest-tools/linux/vslop-logo.sh` - the VirtualSlop logo in an Ubuntu
  guest's boot splash (run by `linux/install.sh`; the logo is
  `docs/assets/vslop-icon.png`). `tests/test_guest_logo.sh`
- the HCS engine's guest side (docs/HCS_ENGINE.md "Preparing the guest"):
  `tools/guest-agent/win/vslop-screen.c` (the VSlopScreen service: the
  fast view's capture, input replay, the staged folder; its desktop
  duplication in `screen_dup.c` and `screen_dxgi.c`, its decisions in
  `screen_core.c`, tests `test_screen_core.sh` and
  `test_screen_wine.sh`) and `vslop-vdd.c`
  (the helper for the Virtual Display Driver and the virtual sound card),
  `screen_sound.c` and `sound_wasapi.c` (`-sound`: the guest's sound and
  microphone, `test_sound_wine.sh`), built by `make windows`; the
  stream's messages in `src/core/fastview_proto.h`; on the disc
  `windows\screen`, `windows\vdd` (the pinned VDD),
  `windows\vad` (the pinned virtual sound card),
  `windows/hcs-prep.ps1`, `install.ps1 -Screen/-HcsPrep`, and
  `linux/gpup/` (dxgkrnl through DKMS, `vslop-gpup.service`, the Linux
  staged folder). `tests/test_guest_gpup.sh`. The research probes and
  run scripts stay in `tools/gpup-hcs/`
- `src/dev/tpm_ppi.asl` - the TPM's PPI/memory-clear `_DSM` (SSDT source);
  `src/dev/tpm_ppi_aml.h` is generated from it by `tools/make_tpm_ppi.py`
  (needs ACPICA's iasl; do not edit by hand); `tests/test_tpm_ppi.sh`
  (+ `tpm_ppi_test.asl`), `tests/test_tpm_ppi_linux.sh` (+ `.py`)
- `src/dev/dev_virtio_input.c` - virtio-input (`-virtio-input`);
  `src/core/input.c` routes host input to it, USB or PS/2;
  `src/core/profile.c` - `-profile secure`; `tests/test_virtio_input.sh`
  (+ `.c`), `tests/fuzz/fuzz_virtio_input.c`,
  `tests/test_virtio_input_linux.sh` (+ `tests/vin_evtest.c`, a static
  evtest for the guest's initramfs)
- `src/dev/dev_virtio_rng.c` - virtio-rng (`-rng`, on by default; entropy
  from `host_random()`, 64 KB per doorbell, 1 MB/s); `tests/test_virtio_rng.sh`
  (+ `.c`), `tests/fuzz/fuzz_virtio_rng.c`, `tests/test_virtio_rng_linux.sh`
- `src/dev/dev_virtio_mem.c` - virtio-mem (`-mem-max`, off by default):
  memory added and taken back while the guest runs (docs/LIVE_MEMORY.md);
  `src/ctl/ctl_memory.c` (`memory`, `memory set`), `src/manager_mem.h`;
  `tests/test_virtio_mem.sh` (+ `.c`), `tests/fuzz/fuzz_virtio_mem.c`,
  `tests/test_live_memory_linux.sh`
- `src/dev/dev_virtio_blk.c` - virtio-blk (`-hd-bus virtio`); `tests/test_virtio_blk.sh`
  (+ `.c`), `tests/fuzz/fuzz_virtio_blk.c`, `tests/test_virtio_blk_linux.sh`
  (KVM: Alpine, OVMF, full drive, VDI, AHCI comparison)
- `src/dev/dev_nvme.c` - NVMe 1.4 controller (`-hd-bus nvme`, PCI 00:10.0,
  one namespace = `-hda`); `tests/test_nvme.sh` (+ `.c`),
  `tests/fuzz/fuzz_nvme.c`, `tests/test_nvme_linux.sh` (KVM: Alpine, OVMF,
  full drive, VDI, virtio-blk comparison); the disk guard in
  `tests/test_disk_guard.sh`
- `src/dev/dev_virtio_net.c` - virtio-net (`-net user,model=virtio`);
  `tests/test_virtio_net.sh` (+ `.c`), `tests/fuzz/fuzz_virtio_net.c`;
  `tests/test_net.sh` with `NET_MODEL=virtio`; `build/bench_net -virtio`
- `src/dev/fseg_layout.h` - where the built-in BIOS's tables sit in the F
  segment (header-only); `tests/test_fw_tables.sh` (+ `.c`)
- `src/dev/dev_smbios.c` - SMBIOS tables (`-uuid`); `tests/test_smbios.sh`
  (+ `test_smbios.c`; dmidecode decodes the dumps; Linux guest on KVM)
- `src/core/term_filter.c` - what a guest may write to the host terminal (COM1
  on the terminal, port E9h; SEC-010); `tests/test_term_filter.sh` (+ `.c`)
- `src/host/host_record.c` (+ `rec_avi.c`, `jpeg_enc.c`, `rec_mf_win.c`),
  `src/core/capture.c` - screenshots and recording (control port
  `screenshot`/`record`, `-record`, `-capture-dir`); `tests/test_record.sh`
  (+ `.c`, `tests/avi_check.py`), `tests/test_record_linux.sh`
- `.github/workflows/release.yml`, `release-build.yml`, `dev-build.yml` -
  releases and the "Development build" (docs/RELEASING.md: what the owner
  does to release); `tools/release_tool.py` + `tests/test_release_tool.sh`;
  `tools/release/NOTICE-*.txt` go into the packages
- `src/manager_update.h` (+ `manager_update_core.h`: JSON, versions,
  channels) - vslop-manager's update check; `tests/test_update.sh`
  (+ `.c`), `tests/fuzz/fuzz_update.c`; the Windows side in
  test_manager.sh's `--selftest`
- `tests/test_compat.sh` - the format freeze (0.4): loads what vslop 0.2
  and 0.3 wrote, kept in `tests/compat/0.2/` and `tests/compat/0.3/`;
  `tests/compat/make_fixtures.sh` writes a release's fixtures with that
  release built from its tag (once per release), `compat_cfg.c` (vm.cfg
  written and read through any release's code), `compat_run.py` (drives a
  vslop through its control port), `diskmark.S` (a boot sector that reads
  and writes the disk's first bytes); docs/CONTROL_API.md the control port
  as a stable API
- `src/version.h` - the version number (docs/RELEASING.md, CHANGELOG.md);
  `tools/check_hardening.py` + `tests/test_hardening.sh` - the build
  hardening check; docs/REVIEW_POLICY.md + `.github/CODEOWNERS` - review
  of guest-facing code
- `src/dev/dev_fw.c` - external firmware (`-bios`) loading and its persistent
  variable store (`-bios-vars`, for Secure Boot, Stage 4b). `src/dev/dev_pflash.c` - the
  store's flash chip (pure state machine). `tests/test_fw_vars.sh`
  (+ `test_fw_vars.c`) with real file I/O, no hypervisor;
  `tests/test_uefi_flash.sh` real OVMF on KVM incl. Secure Boot;
  `tests/fuzz/fuzz_pflash.c`; `tools/build_ovmf.sh` builds OVMF (owner)
