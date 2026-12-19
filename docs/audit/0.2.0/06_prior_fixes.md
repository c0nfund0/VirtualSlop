# 06 — Verification of previously reported findings at `dafe81f`

All prior findings documented in `SECURITY.md` were re-verified in the pinned tree. Both
`security/*` fix branches are merged into `dafe81f`.

| Prior finding | Verdict at `dafe81f` | Where verified |
|---|---|---|
| SEC-001 INT 13h 64-bit address wrap (host R/W) | **Fixed, correct** | `bios_disk.c:196` `gpa_low(a, (uint64_t)cnt * d->ssz)`; CHS `:158`; packet `chk(pk,16)`; `guest_mem.c` wrap-safe `n <= size - a` form |
| SEC-002 fw_cfg DMA wrap (host write) | **Fixed, correct** | `dev_fwcfg.c:77,85` both `gpa_ptr` calls checked without a sum; `fw_skip` saturates at 2^32−1 |
| SEC-003 IDE NULL deref on empty slot | **Fixed** | `dev_ata.c:329,395,548` `if (!d->disk) return;` |
| SEC-004 xHCI self-linking ring endless loop | **Fixed** | `dev_xhci.c:866-870` doorbell loop ≤256; `ring_peek` ≤8 link hops `:273`; cmd ring ≤256 `:367` |
| SEC-005 AHCI PRDT read twice, second pass unbounded | **Fixed** | `dev_ahci.c:357-364` command table copied **once**; each PRDT entry `gpa_ptr`-checked at `:178` |
| SEC-006 device lock held across long/guest-chosen waits | **Fixed** | per-kick budgets: vblk 32 MB, e1000e 4 MB/1024 desc, AHCI 64 MB + worker generation counters; INT 15h AH=86h releases the lock in 10 ms steps (`machine.c:143`) — **but see AUD-04/05/08: virtio-fs/gpu/net lack budgets** |
| SEC-007 IDE bus-master shift ≥32 UB | **Fixed** | `dev_ata.c:502,517` byte loop `off < 8` |
| SEC-008 `lba + cnt > nsec` wrap | **Fixed** | `bios_disk.c:125,201-206`, `dev_virtio_blk.c:95,165`, `dev_ata.c:168,651,681-697`, `dev_ahci.c:314` — all the wrap-safe `lba > nsec \|\| cnt > nsec - lba` form |
| SEC-009 guest-triggerable `die()`/exit | **Fixed** | triple fault → reset; unknown exits → `crash()` parks CPUs (`vm_crash.c`); refused MSIs dropped with cap; remaining `die()`s are start-up only |
| SEC-010 guest output → host terminal unfiltered | **Fixed** | `term_filter.c` on serial both platforms + port E9h (capped 16 MB, `bus.c:97-109`); OSC/DCS/C1 dropped — **but see AUD-18 for the CLI snapshot-list path** |
| SEC-011 NAT exposes host loopback services | **Fixed** | `g_net_nohost = 1` default (`net_nohost.c`); `restrict=internet` blocks RFC1918/127/8/169.254/16/etc.; DNS pinned to 10.0.2.3 → host resolver |
| SEC-012 untrusted `.vdi` headers drive huge allocations | **Fixed** | `disk_vdi.c:129-146` caps (bsize ≤ 64 MiB, nblocks ≤ 16 M, …), all size math in u64 against actual file size; block map range- **and** uniqueness-checked |
| SEC-013 robustness notes | **Partially open** | temp-file symlink write still present → AUD-13; rest verified |
| NEW-1/2 (I/O size, shift-64), NEW-3 (csum offset), NEW-4 (VGA fb wrap) | **Fixed, correct** | `vslop_kvm.c:575,1207`, `vslop.c:1017,1046,1120-1123`; `dev_e1000e.c:325,330`, `dev_virtio_net.c:69`; `dev_vga.c:203,307` |
| R3-x (serial tokens, loopback defaults, path policies, vslop_mgr.py hardening) | **Fixed, correct** | `serial_tcp.c` token login (constant-time, 10 s); `control.c` token on TCP; `host_local_listen` 0600/0700 + `SO_PEERCRED`; `vslop_mgr.py` constant-time compare, allowlist, `shell=False`, hash-pinned uploads — residuals noted as AUD-10/12/19 |
| WP-H sandbox always on | **Verified** | `-sandbox` → `die()` (`options.c:314`); applied unconditionally before first reset (`vslop_kvm.c:1927`, `vslop.c:3615`); Linux seccomp allow-list + Landlock + NNP, Windows job object + 6 mitigation policies + privileges stripped (`sandbox_win.c`) |
| WP-J fd budget | **Verified wrap-safe** | `fd_budget.c` `lim > keep+64 ? lim-keep : 64`, `used <= lim && n <= lim-used` |

**Conclusion:** the SEC-001…013 guest-escape class is closed at this commit; no remaining unchecked
`ram + guest-address` path was found in BIOS/core/device code. The new High findings (AUD-01/02) are
in different surfaces (USB/IP threading; untrusted VM-folder files) that the earlier reviews did not
fully cover.
