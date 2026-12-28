<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# RDP: a feasibility study (0.7.0)

The 0.7.0 roadmap item (docs/ROADMAP_1.0.md): "A remote display (RDP),
only if it turns out simple; otherwise it stays after 1.0."

## Verdict

**Not simple.** A usable RDP server for Windows' own client (mstsc) is
about 4 to 6 times the work of our VNC server. It needs a TLS server on
both hosts, and Linux has no TLS library in vslop today. All of it is a
parser of hostile network input that runs before any password check.
FreeRDP does the protocol for us, but it brings a very large library with
a steady flow of security advisories, including in its server code.

Recommendation: RDP stays after 1.0. For 0.7.0, document the guest's own
RDP over bridged networking (no code), and if wanted, wire VNC's clipboard
to the guest agent (1 to 2 agent-days).

## What we have today

- `src/ctl/vnc.c` (677 lines): RFB 3.8, Raw and Hextile, DesktopSize, the
  QEMU extended key event. It binds to 127.0.0.1 unless `-vnc ADDR:PORT`
  names an address. Off loopback `,password=FILE` is required and its
  absence is refused (`vnc_parse_opt()`, AGENTS.md security rule 5).
  Without a password and with `-net user,host` it is refused too
  (`vnc_pw_required()`). The password check is classic VNC DES
  authentication: weak, and the stream is not encrypted. USAGE.md points to
  an SSH tunnel across machines.
- The viewer's clipboard (ClientCutText) is read and dropped. No sound.
- Crypto: the Windows build links `bcrypt` (random numbers). OpenSSL's
  libcrypto is linked only for the TPM (optional; `tools/build_mingw_tpm.sh`
  builds it static, Linux uses the system's). Neither build has a TLS
  library (no libssl, no Schannel code).
- The guest agent already moves clipboard text both ways
  (`src/ctl/agent.h`); HDA already makes sound for the host.

## Option (a): our own minimal RDP server in C

### What mstsc needs

The connection sequence has ten phases ([MS-RDPBCGR] "Connection
Sequence"): X.224 Connection Request/Confirm with the security
negotiation; MCS Connect Initial/Response, a BER-encoded MCS layer with
PER-encoded GCC blocks inside (client core, security, network, cluster
and monitor data); Erect Domain, Attach User, a Channel Join per channel;
the Client Info PDU (user name and password); licensing (the server sends
"no license needed"); Demand Active / Confirm Active with about 15
capability sets; then Synchronize, Control (two), Font List / Font Map.
Only after that can the server send graphics.

- **Security layer.** The client offers protocols in the X.224 request and
  the server picks one ([MS-RDPBCGR] 1.3.1.2). Three choices:
  - Standard RDP Security (RC4, a server RSA key): broken, open to
    downgrade and man-in-the-middle (Portcullis). Not acceptable.
  - TLS (PROTOCOL_SSL) without NLA: the server picks TLS, and the user
    name and password arrive in the Client Info PDU inside TLS. This is
    how xrdp works (it has no NLA), and gnome-remote-desktop's bug report
    shows mstsc offering TLS and the server answering without CredSSP.
    mstsc shows a certificate warning for a self-signed certificate. We
    can check a password from the Client Info PDU, which keeps security
    rule 5. **This is the only realistic choice.** Not run here: whether
    every current mstsc build accepts it without an `.rdp` setting needs
    an experiment (working rule 1).
  - NLA (CredSSP, PROTOCOL_HYBRID): SPNEGO/NTLM or Kerberos inside TLS,
    plus TSRequest ASN.1. On Windows Schannel's sibling SSPs could do part
    of it, but it ties the login to Windows accounts. On Linux it means
    NTLM in our own code. Too big; leave out.
- **TLS on Windows.** Schannel's server side: `AcquireCredentialsHandle`
  (inbound) and `AcceptSecurityContext` (Secur32), with a self-signed
  certificate made with `CertCreateSelfSignCertificate` and kept per VM.
  Unknown: whether Schannel works inside vslop's sandbox (it talks to
  LSASS); this needs a WHP run.
- **TLS on Linux.** No library today. The choices are OpenSSL's libssl
  (the same OpenSSL we already build for the TPM; Apache-2.0) or no RDP on
  the Linux build. Either way, a new dependency or a Windows-only feature.
- **Graphics.** RemoteFX and RDPGFX (the graphics pipeline over a dynamic
  virtual channel, with progressive, ClearCodec, AVC/H.264) are far too
  big. The plain path is enough: fast-path Bitmap Updates with
  uncompressed or interleaved-RLE bitmaps, or the planar codec. Plain
  bitmaps are slow over a LAN at 1080p but work, as VNC's Raw does.
  Resize needs Deactivate-Reactivate (a second capability exchange).
- **Input.** Fast-path scancode and mouse events; they map onto what
  `vnc.c` already feeds (`kbd_raw()`, the tablet). Small.
- **Clipboard (cliprdr, [MS-RDPECLIP]).** A static virtual channel with
  its own format list / data request / data response state machine, and
  chunked channel PDUs. Text only, through the guest agent.
- **Sound (rdpsnd, [MS-RDPEA]).** A static virtual channel: format list,
  training, wave PDUs; PCM only. Needs a tap on HDA's output.

### Size and risk

| Part | Agent-days |
|---|---|
| TLS wrapper: Schannel (Windows) + libssl (Linux), self-signed cert per VM | 3-4 |
| X.224, MCS (BER), GCC (PER), Client Info, licensing, capabilities, finalization | 5-7 |
| Bitmap updates (planar or RLE), resize by reactivation | 3-4 |
| Input (fast-path) | 1 |
| Static virtual channels, cliprdr with the agent | 3 |
| rdpsnd with an HDA tap | 2-3 |
| Unit tests, fuzz targets for every parser, CodeQL clean | 4-5 |
| Options, manager, USAGE.md, SECURITY.md section | 1-2 |
| **Total** | **22-29**, plus WHP bench rounds with mstsc |

About 4,000 to 6,000 lines of C, against VNC's 677.

- **Security risk: high.** Every layer before the password check (TLS
  records, X.224, BER, PER, GCC blocks, the Client Info PDU) is reached by
  any peer that can connect. The parsers are nested length-prefixed
  structures, the pattern behind most FreeRDP advisories (below). Each
  needs a fuzz target. Bound to loopback by default, the risk is
  local processes and, with `-net user,host`, the guest.
- **New dependencies:** Secur32/Crypt32 on Windows (system); libssl on
  Linux (or no RDP there).
- **What the user gets:** mstsc (and any RDP client: Android, macOS,
  Remmina) to the VM's screen, encrypted, with a password, clipboard text
  and sound. No USB, no drive mapping, no several monitors, slower
  graphics than the guest's own RDP.

## Option (b): FreeRDP's server library

- **License.** FreeRDP is Apache-2.0 (GitHub, read 2026-12-28). Apache-2.0
  code may go into a GPL-3.0-or-later program (Apache's GPL compatibility
  page; docs/CODING.md 8). Compatible.
- **Size.** The repository holds about 23.6 MB of C (GitHub's language
  count), roughly 600,000 lines; the server part needs libfreerdp (core,
  codecs, crypto), WinPR (FreeRDP's Windows API layer), the server channel
  code and OpenSSL's libssl. This is larger than all of vslop. The latest
  release is 3.35.0 (2026-12-18).
- **Build on MinGW.** FreeRDP's own MinGW script turns the server on but
  the shadow server off; a third-party page on its Windows build says
  MinGW is not actively maintained in 3.x. We would add a
  `tools/build_mingw_freerdp.sh` like the TPM and virgl ones, pinned by
  commit and SHA-256, with CMake and OpenSSL. A shadow-style glue layer
  (frame source, input sink, audio and clipboard callbacks) is still ours.
- **Size in agent-days:** 8-12 to build, pin, link and glue; then ongoing
  work: each FreeRDP release with a security fix becomes a pull request
  (CODING.md 8), and CodeQL rule 11 covers what we link only if we scan it.
- **Security risk: high, and not under our control.** GitHub lists 100
  FreeRDP security advisories published between 2026-09-29 and 2026-12-19
  alone (27 high). Most are client-side, but server-side ones include a
  pre-authentication remote crash of libfreerdp-server (an assertion in
  `ber_write_integer()` from MCS Connect-Initial), "Unauthenticated input
  injection into FreeRDP shadow sessions via Fast-Path PDUs", a server
  abort on a truncated slow-path input event, and use-after-free, divide by
  zero and out-of-bounds writes in the rdpsnd server channel. Recent NVD
  entries add a server-side heap overflow in the RAIL channel
  (CVE-2026-67298, fixed in 3.29.0). The code is fuzzed and fixed quickly,
  but the rate shows how much hostile-input parsing it holds.
- **New dependencies:** FreeRDP + WinPR + OpenSSL libssl, on both builds.
- **What the user gets:** the most: RDPGFX, H.264 if built with it, NLA,
  sound, clipboard, maybe several monitors. A larger and less auditable
  vslop.exe, and a security record that is FreeRDP's.

## Option (c): no RDP; improve VNC, and point to the guest's own RDP

- **The guest's own RDP.** Windows Pro guests have a full RDP server
  (NLA, RDPGFX, sound, clipboard, drives, USB redirection, several
  monitors). The host cannot reach it through the NAT (no port forwarding
  until after 1.0), but a bridged card (`-net bridge,ifname=NAME`, 0.6,
  docs/BRIDGED_NET.md) puts the guest on the LAN today. Cost: half a day
  of documentation (USAGE.md: enable Remote Desktop in the guest, a
  bridged card, connect mstsc to the guest's address). Risk: none in
  vslop; the guest's RDP is Microsoft's. Limits: Windows Pro/Enterprise
  only, the guest must be booted and logged in, no access to firmware or
  setup screens, and the bridged card's path on WHP has never been run.
- **VNC clipboard through the agent.** Latin-1 `ClientCutText` /
  `ServerCutText` to and from `agent.h`: 1-2 agent-days, a small parser
  that already exists (we skip the text today). The UTF-8 Extended
  Clipboard pseudo-encoding (0xc0a1e5ce, rfbproto) is zlib-compressed;
  vslop has no zlib, so it would need an inflater: +2 days, not worth it
  now.
- **VNC sound.** The QEMU Audio messages (rfbproto) carry raw PCM; few
  viewers support them (QEMU's own family, such as gtk-vnc). 2 days; low
  value for mstsc users.
- **VNC over TLS (VeNCrypt, rfbproto).** The same TLS work as (a), 3-4
  days, and it brings the same libssl question on Linux. TigerVNC's viewer
  supports it. This would fix VNC's weak point (DES and no encryption) but
  an SSH tunnel already does that.
- **Security risk:** low for the clipboard (one length-checked message,
  rule 3 bounds); medium for TLS. **New dependencies:** none for the
  clipboard.

## Comparison

| | Agent-days | Risk (hostile input) | New dependencies | User gets |
|---|---|---|---|---|
| (a) own RDP | 22-29 | high, all new code, pre-auth parsers | libssl (Linux) | mstsc, TLS, password, clipboard, sound, slow plain bitmaps |
| (b) FreeRDP | 8-12, then ongoing | high, ~600k lines not ours, 100 advisories in 3 months | FreeRDP, WinPR, libssl | the fullest RDP; a large binary |
| (c) guest RDP doc | 0.5 | none in vslop | none | full RDP for Windows Pro guests on a bridged card |
| (c) VNC clipboard | 1-2 | low | none | clipboard text in any VNC viewer |

## Sources (read 2026-12-28)

- [MS-RDPBCGR] Connection Sequence:
  https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpbcgr/023f1e69-cfe8-4ee6-9ee0-7e759fb4e4ee
- [MS-RDPBCGR] 1.3.1.2 Security-Enhanced Connection Sequence:
  https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpbcgr/49e2791f-72d0-4229-92b7-8f32c48a7206
- Downgrading RDP connections (Portcullis):
  https://labs.portcullis.co.uk/blog/downgrading-rdp-connections-and-how-to-avoid-it
- gnome-remote-desktop and mstsc, CredSSP unsupported, TLS offered:
  https://bugzilla.redhat.com/show_bug.cgi?id=2189376
- xrdp without NLA, `security_layer=tls`:
  https://forums.freebsd.org/goto/post?id=719904
- AcceptSecurityContext (Schannel):
  https://learn.microsoft.com/en-us/windows/win32/secauthn/acceptsecuritycontext--schannel
- Apache License and GPL compatibility:
  https://www.apache.org/licenses/GPL-compatibility.html
- FreeRDP repository (license, language sizes, release 3.35.0) and its
  security advisories (GitHub API):
  https://github.com/FreeRDP/FreeRDP ,
  https://github.com/FreeRDP/FreeRDP/security/advisories
- CVE-2026-67298 (server-side RAIL heap overflow):
  https://www.rapid7.com/db/vulnerabilities/cve-2026-67298/
- FreeRDP 3.24.0 MinGW build script (server on, shadow off):
  https://sources.debian.org/src/freerdp3/3.24.0%2Bdfsg-2/scripts/mingw.sh
- FreeRDP Windows build notes (third-party; MinGW not maintained in 3.x):
  https://mintlify.wiki/FreeRDP/FreeRDP/building/windows
- The RFB protocol (VeNCrypt, QEMU Audio, Extended Clipboard):
  https://github.com/rfbproto/rfbproto/blob/master/rfbproto.rst
