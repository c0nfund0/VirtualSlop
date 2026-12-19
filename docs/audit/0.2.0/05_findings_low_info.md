# 05 — Findings: Low and Info severity

## Low

| ID | Title | Location | Notes / fix |
|---|---|---|---|
| AUD-08 | virtio-net TX per-kick budget is ~16× the e1000e one (DoS) | `src/dev/dev_virtio_net.c:147-170` | 4 passes × 256 pkts ≈ 64 MB memcpy + 1024 host sends per doorbell under lock, vs `E1K_TX_WORK_MAX` 4 MB (`dev_e1000e.c:379`). Add a byte budget with `tx_more` continuation. |
| AUD-09 | `-serial tcp:` on non-loopback without a token is only a warning | `src/ctl/serial_tcp.c:159-162` | `-vnc` hard-refuses the same case (`vnc.c` `vnc_parse_opt`); make serial refuse too (foot-gun asymmetry). |
| AUD-10 | VNC security type "None" on loopback is reachable cross-VM | `src/ctl/vnc.c:233-241` | With `-net user,host` a guest reaches `10.0.2.2:5900` = host 127.0.0.1 and gets keyboard+mouse+screen of any passwordless VNC. Warn on passwordless loopback; require password when `,host` is on. |
| AUD-11 | Control listener: single session, 10 s unauth window, no per-source rate limit | `src/ctl/control.c:1136-1170` | When bound non-loopback, a remote peer can starve the slot with idling connections and gets ~5 token guesses/s (200 ms wrong-token sleep). Cap unauth connections; rate-limit per source. Token itself is a random 128-bit value compared constant-time — no bypass. |
| AUD-12 | `vslop_ctl.py gdb-proxy` accepts hostnames starting with `127.` | `tools/vslop_ctl.py:322-339` | `127.evil.com` passes `startswith("127.")`; if DNS resolves it off-loopback, the tokenless gdb relay binds publicly. Resolve first and require `ipaddress.ip_address(...).is_loopback`, or accept literal IPs only. |
| AUD-13 | `host_save_file()` writes via predictable `NAME.new` following symlinks/reparse points | `src/vslop_kvm.c:286-297`, `src/vslop.c:325-329` | POSIX: `open(...O_CREAT\|O_TRUNC...)` without `O_EXCL\|O_NOFOLLOW`; Windows: `CREATE_ALWAYS` without `FILE_FLAG_OPEN_REPARSE_POINT`. A local attacker pre-plants `state.new → ~/.ssh/authorized_keys` in a writable dir (e.g. `-tpm /tmp/state.tpm`). SEC-013 residual. Fix: `O_EXCL\|O_NOFOLLOW` + random suffix / `CREATE_NEW` + reparse-point open. Inconsistent with `vlp_spawn`/`rec_create`, which do it right. |
| AUD-14 | `-m` unbounded: `mb << 20` wraps near 2^44 | `src/core/options.c:43`, `src/core/base.c:28-33` | `ram_set_mb(2^44-1)` makes `total` wrap so the allocation (3 MB) < `ram_size` (3 GB) — invariant silently broken; crashes today, but reject `mb > 1<<24` or use checked multiplication. Trusted CLI input, hence Low. |
| AUD-15 | `.vbox` import uses attacker-named `location` as the read-write disk | `src/manager_core.h:1131,1255` | Absolute/UNC paths pass unchanged. Refuse or explicitly confirm paths outside the `.vbox` folder. |
| AUD-16 | Manager TCP fallback sends the control token before verifying the peer | `src/manager_service_win.h:442`, `src/manager_win.c:932` | Greeting only checked to start with `"OK"`; a local squatter on 127.0.0.1:PORT harvests the token. Require the full greeting first, or re-randomize the token per start. |
| AUD-17 | USB/IP slot reuse / attach race | `src/dev/usb_pass.c:386-391`, `:561-564` vs `:234-247` | A stale reply can complete a *different* URB (clamped, so no OOB — correctness only, spurious detach); a racing attach can double-close a host fd (fd confusion). Re-validate `q->x` after re-locking; add a `PS_ATTACHING` state. |
| AUD-18 | `vslop -snapshot list` prints cfg-controlled names/notes with C1 controls unfiltered | `src/disk/disk_snap_ops.c:671,674`, lexer `src/core/vslop_config.c:65` | UTF-8-encoded C1 (U+0080–U+009F, e.g. CSI U+009B, OSC U+009D) passes the lexer → terminal escape injection (same class as SEC-010, CLI path). Pipe through `src/core/term_filter.c`. |
| AUD-19 | `vslop_mgr.py resolve()` double-realpath TOCTOU | `tools/vslop_mgr.py:377-394` | `norm(p)` checked, then a **second** `os.path.realpath(p)` returned — a symlink swapped between the two escapes the allowed roots. `return real;` (the checked one). |
| AUD-20 | Misc hardening | `tools/build_ovmf.sh:41,56`; `src/manager_service_win.h` (`svc_helper_remove`); `src/disk/disk_vdi.c:230-244` | EDK2 cloned at a mutable tag (pin the commit SHA); `service.grants` parsed leniently and left behind on the failure path (only revoke-DoS impact); folder scan caps entry count (200k) but not aggregate bytes — thousands of 16 MB `.vbox` files make opening one small `.vdi` read gigabytes. |

## Info

| ID | Note | Location |
|---|---|---|
| AUD-21 | VNC DES challenge falls back to clock-derived bytes if the OS RNG fails — fail-open; also VNC auth is DES with ≤8-char passwords (documented weak, no encryption). Fail closed on RNG failure. | `src/ctl/vnc.c:234-235` |
| AUD-22 | Port-0xE0 BIOS trap accepted from any guest mode, even under `-bios`/`-kernel` — contained by the `gpa_*` checks; gate on built-in-BIOS-only + real mode as hardening. | `src/vslop_kvm.c:1187`, `src/vslop.c:1019` |
| AUD-23 | Landlock rules are at parent-folder granularity and capped at 48 paths (silent drop past that); on Landlock ABI < 4 an escaped guest can still `bind()` a new TCP port. | `src/core/sandbox.c:43-51`, `src/host/sandbox_posix.c` |
| AUD-24 | NAT counts a segment as sent when the frame was dropped (guest MAC unknown) — recovered by retransmit; UDP/ICMP/DHCP accept any source IP (contained: replies go to the guest). | `src/net/net_user.c:236` vs `:388`, `:1021-1024` |
| AUD-25 | VDI writer uses native-endian in-place header writes (fine on x86-only hosts; would corrupt images on big-endian); reopen-for-write compares only part of the header; only 4 local socket paths are unlinked at exit. | `src/disk/disk_vdi.c`, `src/host/host_posix.c:99` |
