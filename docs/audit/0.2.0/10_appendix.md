# 10 — Appendix

## Severity rubric

| Severity | Meaning |
|---|---|
| Critical | Host code execution / arbitrary file access with default configuration, or trivially exploitable guest escape |
| High | Host code execution or arbitrary host-file read/write under documented but non-default usage (opt-in features, malicious input files), or a reliable race |
| Medium | Denial of service of the host process, local privilege/info issues with preconditions, supply-chain gaps with mitigations |
| Low | Hardening gaps, robustness issues, local-only foot-guns with preconditions |
| Info | Observations, residual documented risks, portability/cosmetic notes |

## Files / areas reviewed

- `src/bios/` (INT 10/13/15/16/74/08 handlers, boot), `src/core/` (guest_mem, machine, options,
  vslop_config, sandbox, profile, snap_fmt, capture, term_filter, fd_budget, mem_pages, log, input,
  vm_crash, linux_boot), `src/dev/` (virtio core + blk/net/gpu/fs/serial/input, ahci, ata/hda,
  e1000e, xhci + usb_pass + usb_hid, fwcfg/fw, pflash, tpm, vga/display, pci, acpi, cmos, pic/pit,
  i8042, ioapic, pm, smbios), `src/disk/` (vdi, vdi_diff, vbox, snap, snap_ops, guard, drives),
  `src/ctl/` (control, agent, agent_proto, vnc, gdbstub, serial_tcp, vmlib, ctl_options),
  `src/net/` (net_user NAT, net_nohost, usbip), `src/host/` (posix/win hosts, sandbox_*, fs backends,
  record/rec_avi/rec_mf_win/jpeg_enc, audio, win_acl), `src/rust/` (pflash), `src/manager_win.c` +
  `manager_*.h`, `service_win.h`, `attach*.h`, `close_win.h`, `vmwin_win.h`, `vmlib_*.h`,
  `vslop.c`, `vslop_kvm.c`, `vslop.rc`/`versioninfo.rc`.
- `tools/` (vslop_mgr.py, vslop_ctl.py, vslop_mgrctl.py, vslop_emu.py, vslop_serial.py,
  release_tool.py, release/, fetch_*.sh, build_ovmf.sh, build_mingw_tpm.sh, third_party.lock,
  guest-tools.lock, check_hardening.py, test_shard.py), `tests/` (incl. `tests/fuzz/` 18 targets,
  `race_ahci.c`), `.github/workflows/` (all 7), `Makefile`, `build.bat`, `README.md`,
  `SECURITY.md`, `CHANGELOG.md`, `AGENTS.md`, `docs/`.

## Stats

- `src/`: 56,161 LOC (C/H/Rust/asm); device emulators `src/dev/`: ~26.5 kLOC; `src/disk/`+`src/ctl/`+
  `src/net/`: ~11.7 kLOC; Windows manager surface (`manager_win.c` + `manager_*.h` + service/attach/
  ACL): ~7.6 kLOC.
- 18 fuzz targets; 7 GitHub workflows, all third-party actions SHA-pinned.
- Review tracks: 6 parallel deep-dives + lead verification of every cited line; ~40 file:line
  references in findings.

## Disclaimer

This is an independent, point-in-time, AI-assisted source audit of commit
`dafe81f595affee5a0d006ca67687c65daa2b901`. It is not a certification and does not guarantee the
absence of vulnerabilities. No dynamic exploitation was performed; the in-repo fuzz/CI suite
(`make test`, `fuzz.yml`) is the complementary ongoing control. Report issues privately per
the project's disclosure policy before public discussion.
