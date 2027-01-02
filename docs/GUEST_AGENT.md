# Guest agent: clipboard, file transfer and drag and drop, addresses, shutdown, clock

Design for shared clipboard (text) and file transfer in both directions
between the host and a Windows or Linux guest (branch feature/guest-agent,
2026-12-18). Before this, the only thing was Ctrl+Shift+V, which types the
host's clipboard as key presses.

## Pieces

    host                                    guest
    ----                                    -----
    window / SDL / control port             vslop-agent (user session)
      | clipboard, drops, commands            | clipboard, Downloads\vslop,
      v                                       | "Send to > VirtualSlop host"
    src/ctl/agent.c   (session, files)        |
    src/ctl/agent_proto.c (framing, names) <--+--> same agent_proto.c
      |                                       |
    src/dev/dev_virtio_serial.c   <== virtio-serial port ==>  vioserial (Windows)
    (virtio-console, 1AF4:1043, 00:06.0)                      virtio_console (Linux)
    port 1 "org.virtualslop.agent.0"

**Device**: virtio-serial (virtio-console with MULTIPORT, OASIS virtio 1.2
section 5.3) on the existing modern virtio PCI transport
(`src/dev/dev_virtio.c`), PCI 00:06.0, 1AF4:1043. Two ports' worth of
queues (port 0 is never added, as QEMU reserves it for a console; the
agent's port is port 1), six queues. The guest sees the port by name:
Linux as `/dev/virtio-ports/org.virtualslop.agent.0` (udev; the agent also
finds it through `/sys/class/virtio-ports/*/name`), Windows through
virtio-win's vioserial driver as `\\.\Global\org.virtualslop.agent.0`.
virtio-serial needs no protocol of its own; it is a byte pipe with
open/close events, which is all the agent needs, and both guest OSes have
an in-box (Linux) or signed (virtio-win) driver for it.

**Why not** the alternatives: a virtio-vsock device needs a socket stack
on the host side and Windows' viosock driver is less mature; QEMU's
guest agent (qemu-ga) speaks JSON over the same kind of port but has no
clipboard or user-session part; SPICE's vdagent protocol is large and its
Windows agent is tied to the QXL/SPICE stack.

**Option**: the device is on by default since 2026-12-19 (before: with
`-agent`, or with `-guest-tools`, whose disc carries the agents); `-agent
off` or `-noagent` turns it off (`agent = off` in `-config`), and under
`-profile secure` only `-agent` turns it on. Further options (all optional):
- `-agent-dir DIR`: where files from the guest land, and where the control
  port's `drop NAME` takes files from. Default: `vslop-transfer` in the
  working folder (for vslop-manager and vslop_mgr.py: the VM's folder),
  made on first use. Named by the owner only (docs/CODING.md 2.7).
- `-agent-clip both|to-guest|from-guest|off` (default both).
- `-agent-files both|to-guest|from-guest|off` (default off since 0.7.0;
  vm.cfg `agent-files`, the manager's Settings > Shared folders > "Drag
  and drop"). Off, the window takes no drops, `drop` is refused and the
  host refuses every file the guest sends, so a guest can put no file on
  the host unless the owner turned it on for that VM.

## Transports

One protocol, two transports (docs/ENGINES.md: one guest tools package,
one guest channel):

| Engine | Host | Guest |
| --- | --- | --- |
| native | the virtio-serial port above (`agent_init()`) | `\\.\Global\org.virtualslop.agent.0`, `/dev/virtio-ports/org.virtualslop.agent.0` |
| `-engine hcs` | a Hyper-V socket: service port `AGP_HVSOCK_PORT` = 50126 (`HCS_PORT_AGENT`), service id `0000c3ce-facb-11e6-bd58-64006a7986d3`, listened on bound to the VM's own id (`src/host/agent_hvsock_win.c`) | Windows: `AF_HYPERV` to `HV_GUID_PARENT`, that service id; Linux: `AF_VSOCK` to CID 2 (the host), port 50126 (the kernel's `hv_sock`) |

The guest agent uses the port when it is there and the Hyper-V socket
otherwise (a port that is there but refuses, such as access denied, is not
passed over). It retries with a backoff: 1, 2, 4 ... 16 s between
attempts while nothing answers, back to 1 s once the host said hello (a
host that accepts and drops the connection makes no tight loop either).
Windows connects within 2 s (`HVSOCKET_CONNECT_TIMEOUT`); its ws2_32
functions are looked up at run time from System32, as wtsapi32's, so
every build line links the agent unchanged. Linux: `--vsock CID:PORT` uses
only the socket (tests: CID 1 is the machine itself).

On the host, `src/ctl/agent.c` takes its transport through a seam
(`AgentTransport` in agent.h: one write function that never waits, and
the events open, bytes, room, poll), so both transports run the same
session, parsers and limits. `src/ctl/agent_stream.c` runs a connected
stream: one connection at a time on the listener's thread, at most 64 KB
read per wake and handed to agent.c under the device lock, writes cut
short when the socket is full and continued when it takes bytes again
(room), a poll every 50 ms. A session is one connection: when it ends,
a half-received file is deleted and waiting requests end, as when the
port closes. The listener accepts the next connection only after the
current one ended, at most four a second. With HCS the control port's
`agent`, `clipboard` and `drop` work as with the native engine, and the
VM window's Devices > Send files, Open received files and the clipboard
(`src/agent_win.h`, shared by both windows) do too. Snapshots do not
apply (HCS has none).

## Protocol (src/ctl/agent_proto.h)

A byte stream of messages. Each message: an 8-byte header, little-endian:
`u16 magic 0x5356 ("VS")`, `u16 type`, `u32 body length`, then the body.
Bodies are at most `AGP_BODY_MAX` (1 MiB + 16). A bad magic, an unknown
length or a malformed body ends the session: the receiver drops everything
until the guest closes and reopens the port (the host) or reconnects (the
guest). Types:

| type | name        | body                                                   | direction |
|------|-------------|--------------------------------------------------------|-----------|
| 1    | HELLO       | u16 version (2; 0.3's agents 1), u16 flags, u32 caps, name (<= 64) | both |
| 2    | CLIP_TEXT   | UTF-8 text, no NUL, <= 1 MiB                           | both      |
| 3    | FILE_START  | u32 id, u32 0, u64 size, UTF-8 name (1..255 bytes)     | sender    |
| 4    | FILE_DATA   | u32 id, data (1..64 KiB)                               | sender    |
| 5    | FILE_END    | u32 id                                                 | sender    |
| 6    | FILE_DONE   | u32 id, u32 status (0 ok, else AGP_E_*)                | receiver  |
| 7    | FILE_CANCEL | u32 id                                                 | sender    |
| 8    | INFO_REQ    | u32 id                                                 | host      |
| 9    | INFO        | u32 id, u8 count, interfaces (below)                   | guest     |
| 10   | POWER       | u32 id, u32 action (1 power off, 2 restart)            | host      |
| 11   | TIME_SET    | u32 id, u32 nanoseconds, u64 seconds since 1970 (UTC)  | host      |
| 12   | REPLY       | u32 id, u16 the request's type, u16 status             | guest     |
| 13   | DROP_BEGIN  | u32 batch (not 0), u32 files (1..4096)                 | host      |
| 14   | DROP_END    | u32 batch, u32 files received well (0..4096)           | host      |
| 15   | WIN_WATCH   | u32 on (0 or 1)                                        | host      |
| 16   | WIN_LIST    | u32 seq, u16 screen w, u16 screen h (1..16384), u16 count (0..64), u16 0, count x (i32 x, i32 y, u32 w, u32 h) | guest |
| 17   | XFER_BEGIN  | u32 id, u32 target, u32 entries (1..10000), u32 0, u64 bytes (<= 64 GiB), sender's name (<= 64 bytes) | sender |
| 18   | XFER_ENTRY  | u32 id, u8 kind (1 file, 2 folder), 3 zero bytes, u64 size, path (<= 1024 bytes, `/` between parts) | sender |
| 19   | XFER_DATA   | u32 id, data (1..65536 bytes)                          | sender    |
| 20   | XFER_END    | u32 id, u32 0 all sent / 1 cancelled                   | sender    |
| 21   | XFER_CREDIT | u32 id, u32 more bytes allowed (<= 1 MiB)              | receiver  |
| 22   | XFER_STATUS | u32 id, u32 status, u32 files taken                    | receiver  |
| 23   | TARGETS_REQ | u32 id                                                 | guest     |
| 24   | TARGETS     | u32 id, u16 status, u16 count (<= 32), each: u32 target (not 0), u8 state, u8 length (1..64), name | host |

HELLO's version: 3 since 0.7.0 (protocol 3 adds DROP_BEGIN/DROP_END,
the FILE_DONE status 9, "too many files", and seamless mode's
WIN_WATCH/WIN_LIST). HELLO: the host sends one with flag 1 (`AGP_HELLO_REQUEST`) when its
session starts - the guest opened the port, or a snapshot was loaded - and
the guest agent answers with its own; the host answers a guest's HELLO
with flag 0. The session counts as up once the host has the guest's HELLO
(a guest agent that connects first just sends it unasked).

caps: 1 clipboard to guest, 2 clipboard from guest, 4 files to guest,
8 files from guest; protocol 2: 16 interfaces (INFO), 32 shutdown
(POWER), 64 clock (TIME_SET), named only by the guest; protocol 3: 128
drop batches (DROP_BEGIN/DROP_END), 256 window lists (WIN_WATCH/WIN_LIST,
seamless mode), both named only by the guest. The host's HELLO says what the owner allows
(`-agent-clip`, `-agent-files`); the guest's what it can do. Unknown
message types with a well-formed header are skipped (later versions may
add some); unknown caps bits are ignored.

**Requests (protocol 2, since 0.4).** The host asks, the guest answers
with the same id: INFO_REQ with INFO, POWER and TIME_SET with REPLY
(status 0 done, 1 unknown request, 2 not allowed, 3 failed, 4 malformed or
out of range). A protocol 2 agent answers any request type it does not
know with REPLY status 1, so later requests degrade to "update the guest
tools"; a protocol 1 agent (the 0.3 disc) answers nothing, so the host
never sends it what its caps do not name and says the same at once.
POWER is answered before the guest acts (the shutdown may end the
agent); a failure after that comes as a second REPLY. INFO's body:
`u32 id, u8 count (<= 16)`, then per interface `u8 name length (1-63),
name, u8 MAC length (0 or 6), MAC, u8 address count (<= 8)` and per
address `u8 family (4 or 6), u8 prefix (<= 32 or 128), 4 or 16 bytes`;
nothing may follow, the body is at most 3461 bytes. The agents leave out
interfaces that are down, loopback interfaces and loopback addresses.
TIME_SET's seconds must lie in 2000-01-01..2200-01-01.

**Drop batches (protocol 3, since 0.7.0).** Files dropped together on the
window, chosen together in Send files, or sent by one `drop`, are a
batch. To a guest whose HELLO names cap 128 the host sends DROP_BEGIN
before the batch's first FILE_START and DROP_END after its last file is
over (FILE_DONE, or the host could not open it), with the number the
guest took well. Neither is answered. The guest agent shows its folder
once at DROP_END when anything came, and never opens a received file;
without a batch (an older vslop) it keeps the old rule (Windows: the
folder at most once per 10 s). An older agent gets no DROP_* and the
files as before. If the guest agent reconnects in the middle, the
batch's DROP_BEGIN goes again to the new session. The host ignores
DROP_* from the guest; a malformed one is ignored by the guest agent.
The protocol is stable since 0.4: see "Stable since 0.4" below.

**Window lists (protocol 3, since 0.7.0; seamless mode,
docs/SEAMLESS_DESIGN.md).** The host sends WIN_WATCH 1 to a guest whose
HELLO names cap 256 when seamless mode starts (and to each new session
while it is on), WIN_WATCH 0 when it ends. Between the two the guest
agent sends WIN_LIST at once and then whenever its list of top-level
windows changed: the Windows agent polls every 200 ms (EnumWindows;
visible, not minimized, not cloaked, the desktop left out, DWM's visible
frame bounds), the Linux agent every 500 ms on X11 (`wmctrl -d`,
`wmctrl -lG`, `xwininfo -root -tree`, `xprop`; current desktop and sticky windows, the
desktop window left out; no cap on Wayland or without those programs).
Rectangles only, no titles. The host checks the length against the
count, the screen size and the reserved field (a malformed list ends the
session), clips every rectangle to the screen in 64-bit arithmetic,
keeps only the latest list, and drops lists it did not ask for.
WIN_WATCH from the guest is ignored. On Windows the service relays both
to the logon agent over its pipe.

**Trees of files (caps 512 and 1024, planned for 0.8.0; design:
[GUEST_TO_GUEST.md](GUEST_TO_GUEST.md)).** Files and folders
in one transfer, in either direction: XFER_BEGIN, then for each entry
XFER_ENTRY and, for a file, its bytes in XFER_DATA, then XFER_END. A
folder comes before what is in it. Sent only to a side whose HELLO names
cap 512 (the host's: it takes trees for itself, target 0), so older agents
and older vslops see none of it; FILE_* stays as it is for them. Cap 1024
in the host's HELLO: this guest may list the VMs that take files
(TARGETS_REQ, TARGETS) and send to one (its number as `target`); in the
guest's: it can show that list. Towards a guest the target is always 0 and
BEGIN's name says which VM sends ("" = the host); vslop fills it in, a
name the guest sends is ignored. A target's state is a status number, 0 =
takes files now; its number is good for this session only.

The sender may send ENTRY and DATA only for credit it was given; the first
XFER_CREDIT says the transfer is accepted. An ENTRY costs 1088 bytes
whatever its path, a DATA message its length with the header. At most 1 MiB
is open at a time. A receiver ends the transfer with XFER_STATUS: 0 at the
end, or a reason at any time: FILE_DONE's numbers, or 10 the receiving VM
is being saved, 11 not available, 12 sending to VMs is off, 13 no progress,
14 no guest tools running there, 15 they are too old, 16 paused, 17 too
many transfers in a short time. Every path part goes through the file name
rules below and is defused, on each side it passes; an empty part, `.`,
`..` or more than 32 parts refuse the path.

Clipboard is pushed, not offered and fetched: text is small (1 MiB limit),
and a push needs no request/reply state on either side. Each side
remembers the last text it received and does not echo it back.

Files: one transfer per direction at a time; the sender queues. The
receiver writes into a hidden partial file and gives it its real name only
after FILE_END with the size matching; FILE_DONE reports the outcome, and
the sender stops at once on an error FILE_DONE. Flow control is
virtio-serial's: the host fills the guest's receive buffers as they come
(at most 1 MiB queued per poll), and a guest's write blocks while the host
is busy. Not done: directories (refused with a message; zip them first),
resuming, images on the clipboard (text only), lazy clipboard formats.

**File names** (`agp_name_clean()`, used by both sides): valid UTF-8 only;
`/`, `\`, `:`, `*`, `?`, `"`, `<`, `>`, `|`, control characters and the
Unicode bidirectional controls (U+200E/F, U+202A-E, U+2066-9: they make
`gpj.exe` look like `exe.jpg`) become `_`; leading spaces and trailing
dots and spaces are removed; Windows' reserved names (CON, PRN, AUX, NUL,
COM1-9, LPT1-9, with any extension) get a `_` in front; empty, `.` and
`..` are refused; at most 200 bytes (cut at a character boundary). An
existing file is never replaced: `name (1).ext` ... `name (99).ext`.
With the separators and `:` gone a name can carry no path, absolute or
relative, and no NTFS stream; names are created one at a time under the
folder with no link or reparse point followed (`hfs_*`).

On the host, a name from the guest is also defused (`agp_name_defuse()`,
since 0.7.0): Explorer reads shortcut and shell files while it only shows
a folder, and one pointing at `\\server\icon` makes Windows send the
user's NTLM hash to that server. Names ending in `.lnk`, `.url`, `.scf`,
`.library-ms`, `.searchConnector-ms`, `.website`, `.appref-ms`, `.theme`,
`.themepack`, `.pif`, `.desklink`, `.mapimail`, and `desktop.ini`,
`autorun.inf`, `folder.htt`, get a `_` at the end (`x.url` -> `x.url_`).

## Host side (src/ctl/agent.c)

All state under the device lock, on the vCPU thread (via
`machine_poll()` and the device's queue kicks) or from the window and the
control port (they take the lock). Files are read and written with the
`hfs_*` contract of the shared folders (no link or reparse point is
followed; names are checked against the host's rules too).

- **Clipboard to the guest** (Windows window: `AddClipboardFormatListener`,
  `CF_UNICODETEXT`; SDL window: `SDL_CLIPBOARDUPDATE`): sent only while the
  vslop window has the keyboard focus, or when it gets it after a change,
  so passwords copied in other host programs do not stream into the guest.
- **Clipboard from the guest**: kept by the agent module; the window takes
  it and sets the host clipboard only while it is focused or within 2 s of
  losing the focus (the guest agent notices a copy within half a second);
  otherwise it waits until the window is focused again.
- **Drag and drop in** (Windows `DragAcceptFiles`/`WM_DROPFILES`, SDL
  `SDL_DROPBEGIN`..`SDL_DROPCOMPLETE`): the files dropped together are
  queued as one batch (`agent_send_paths()`, at most 64 waiting); folders
  are refused. The Windows window accepts drops only while file transfer
  to the guest is on (no drop cursor otherwise), and its title shows the
  batch ("to the guest: file 2 of 5, NAME 40%", from
  `agent_drop_state()`) and then how many arrived. In the guest the files
  land in `Downloads\vslop` (Windows) or `~/Downloads/vslop` (Linux), and
  a protocol 3 agent opens that folder once the batch is in (Linux:
  `xdg-open` when `DISPLAY` or `WAYLAND_DISPLAY` is set).
- **Files from the guest** ("drag out"): real drag-out needs the guest
  agent to catch a drag leaving the guest's screen and the host to start
  an OLE drag of a file that does not exist yet; VirtualBox needs a
  kernel-mode helper for it and it is still unreliable there. Done
  instead: in the guest, Explorer's "Send to > VirtualSlop host" (Windows)
  or the file manager's "Send to VirtualSlop host" / `vslop-agent send
  FILE...` (Linux; "Sending from a Linux guest" below)
  send files to the host's `-agent-dir` folder; the Windows window's title
  menu has "Open received files", which opens that folder in Explorer
  (from where they can be dragged anywhere).
- **Budgets**: one incoming file at a time, at most 16 GiB per file and
  64 GiB and `AGENT_RUN_FILES` (10000) files per run (the rest refused
  with status 9), and never with less than 2 GiB left free on the disk;
  the guest's half-written file is deleted on any error, cancel, session
  end or reset. 2 MiB of queued output, 1 MiB clipboard.

Control port (for scripts and agents without a GUI):
- `agent`: whether the guest agent is connected, its name and caps, the
  transfers going on and the last files received.
- `clipboard`: the last text the guest sent (DATA); `clipboard set TEXT`
  sends TEXT (with `keys`' escapes) to the guest as if copied on the host.
- `drop NAME`: send `-agent-dir`/NAME (a bare name) to the guest (a
  batch of one; needs `-agent-files both` or `to-guest`).
- `agent ip`: one line `OK ip NAME MAC ADDR/PREFIX ...; NAME - ADDR/PREFIX`
  (`-`: no MAC; `OK ip none`: no interfaces). The list is asked for at the
  agent's hello; `agent ip` answers at once from the last one and asks
  for a new one for next time when it is older than 10 s (it waits, at
  most 3 s, only when there is none). Names are printable ASCII without
  spaces or `;` (anything else `_`).
- `agent shutdown`, `agent reboot`: the guest agent shuts the guest down
  or restarts it (OK once it agreed; 3 s at most).
- `agent time-sync`: the guest's clock set to the host's (UTC).
- `shutdown [SECONDS]` (also the manager's and `vslop stop`'s Shut down,
  and a service stop) tries the guest agent first, then the ACPI power
  button: the button at once when no agent with the shutdown cap is
  connected, it refuses or it does not answer in 3 s, else 30 s later
  if the guest still runs (or at once when the agent reports the
  shutdown failed). SECONDS switches the machine off as before.
  `shutdown button [SECONDS]`: the button alone.

**Clock.** After a snapshot load the guest's clock is the one it had when
the snapshot was saved; after host sleep or a long pause it is behind.
vslop sends the host's time by itself (when the agent can set the clock)
when an agent says hello (since 0.5: an agent started, restarted or given
the right later fixes a clock already behind), after a snapshot load (the
device's `restored` callback), a `resume`, when its polls stopped for
30 s, when the host's wall clock moved 5 s against a monotonic clock that
stops while the host sleeps (Windows: `QueryUnbiasedInterruptTime`, as
`QueryPerformanceCounter` may count the sleep; Linux: `CLOCK_MONOTONIC`),
or when the Windows host says it woke (`WM_POWERBROADCAST`
`PBT_APMRESUMEAUTOMATIC`/`PBT_APMRESUMESUSPEND` to the VM window; then
without waiting for the 10 s below); otherwise at most every 10 s. With
no agent connected at that moment, the hello sends it later. A failure (no right to
set the clock in the guest) is said once per session in `agent`.

Fixed timings (`src/ctl/agent.h`, `src/ctl/agent.c`; not options):

| constant | value | what |
|---|---|---|
| `AGENT_REPLY_MS` | 3 s | longest wait for an answer (control port, shutdown chain, service stop) |
| `AGENT_BUTTON_AFTER_S` | 30 s | the power button after the agent agreed to shut down, if the guest still runs |
| `AGENT_IP_FRESH_MS` | 10 s | an older interface list is renewed at the next `agent ip` |
| `AGENT_TSYNC_MIN_S` | 10 s | at most one automatic clock setting in this time |
| `AG_STILL_NS` | 30 s | polls stopped this long (host sleep, long pause): set the clock |
| `AG_JUMP_NS` | 5 s | the host's wall clock moved this much against its awake clock (`agent_set_awake_clock()`): set the clock |

The guest's answers make the host do nothing it did not ask for: each
counts only for the one request of its kind waiting, by id; unasked
INFO and REPLY messages are dropped; a malformed one ends the session.

## Guest agents (tools/guest-agent/)

`tools/guest-agent/win/` also holds the HCS engine's guest side for
Windows: `vslop-screen.c` (the VSlopScreen service, the fast view's
capture) and `vslop-vdd.c` (the Virtual Display Driver's helper). They do
not speak this protocol; see docs/HCS_ENGINE.md "The fast view".

Protocol 3 (vslop-agent 3, 0.7.0): drop batches as above. Protocol 2
(vslop-agent 2): interfaces from `getifaddrs()` (Linux) or
`GetAdaptersAddresses()` (Windows); shutdown and restart through
`systemctl --no-ask-password poweroff|reboot` (logind lets the desktop
user), else `poweroff`/`reboot` (Linux), or `ExitWindowsEx` with
`SeShutdownPrivilege` (Windows; held by desktop users); the clock through
`clock_settime()` (root or `CAP_SYS_TIME`) or `SetSystemTime()` with
`SeSystemtimePrivilege`. Both agents run as the desktop user, who holds
neither by default. Windows: `install.ps1` (elevated) grants
`SeSystemtimePrivilege` to the user at the desktop, that one account
(LSA `LsaAddAccountRights`), records it under `HKLM\SOFTWARE\vslop-tools`
`ClockRightSids` only when it added the right, and `install.cmd
-UninstallAgent` removes it from those accounts again; `-NoClock` skips
it. It takes effect at the next logon, and UAC strips it from an
administrator's filtered token, so it helps standard users. Linux (0.5):
the clock service below, which `install.sh` sets up where systemd runs;
the desktop agent hands it the host's time when it may not set the clock
itself. Without either the agent answers "not allowed", noted once per
session. `--no-power` and
`--no-time` turn the two off. Nothing the host sends is run as a command.

One C program, `vslop-agent.c`, for both OSes (MinGW for Windows, static
for Linux), linked with `src/ctl/agent_proto.c`.

- **Windows**: runs in the user's session (the clipboard needs the
  desktop), started at logon from `HKLM\...\Run`; installed by the guest
  tools disc's `install.ps1` (with vioserial) into
  `Program Files\vslop-tools\agent`, plus a "VirtualSlop host" entry in the
  Send To menu. A hidden window gets `WM_CLIPBOARDUPDATE` and
  `WM_COPYDATA` (from `vslop-agent.exe send FILE...`, which is what Send To
  runs); the port is read and written with overlapped I/O from the same
  thread (an event in its message loop). The agent is not signed (vslop's
  own build); install.ps1 copies it to Program Files, where only
  Administrators can replace it, and `explorer.exe` starts it at once in
  the user's session without elevation.
  Without the port (no driver, or vslop started without the device) it
  retries every 5 s.
- **Linux**: `vslop-agent` (daemon) and `vslop-agent send FILE...`; the
  daemon listens on `$XDG_RUNTIME_DIR/vslop-agent.sock` (owner only, peer
  uid checked). Clipboard on Wayland (`WAYLAND_DISPLAY` set): next
  paragraph; else `xclip` (X11), polled once a second; `--clip file:PATH` uses a plain file instead
  (tests, consoles). `vslop-agent status` asks the running agent whether
  it is connected (exit 0), or why not (exit 3; 1 = not running).
  The disc's `linux/install.sh` (run as the desktop user) does the whole
  set-up, idempotent: one sudo call installs the session's clipboard tool
  (wl-clipboard or xclip; apt-get, dnf, zypper, pacman or apk) and writes
  `/etc/udev/rules.d/70-vslop-agent.rules`
  (`KERNEL=="vport*", ATTR{name}=="org.virtualslop.agent.0", TAG+="uaccess"`:
  the user at the seat gets the port, as for sound cards; a second rule
  switches on a CPU added while the guest runs, `-max-cpus`), then
  `udevadm control --reload` and `udevadm trigger --action=change
  --subsystem-match=virtio-ports` (that form applied the ACL at once);
  copies the agent to `~/.local/bin` (built from the disc's `linux/src`
  with cc if the static binary does not run), adds
  `~/.config/autostart/vslop-agent.desktop`, starts it and waits for
  `status`. It says clearly when the VM has no agent port (vslop started
  without `-agent`). `--no-packages`, `--no-root` (print the root
  commands), `--no-start`, `--no-send`. Test: `tests/test_guest_install.sh` (fake
  root and HOME, stubbed sudo/apt-get/udevadm, a pty as the port).

**Sending from a Linux guest** (0.7.0). `vslop-agent send [--wait]
[--notify] [--uri] [--] FILE...` hands the files to the running agent.
Plain, it returns once they are queued. `--wait` stays until the host has
answered for every file (FILE_DONE) and prints each outcome; nothing stays
queued when vslop cannot be reached. `--notify` is `--wait` with the
outcome as a desktop notification (`notify-send`, else `kdialog`, run
without a shell). `--uri` takes `file://` URIs. Exit status: 0 all sent
(plain: queued), 1 not, also when file transfer is off for the VM (the
host's HELLO lacks cap 8). On the agent's socket a leading `wait` item asks
for the outcomes; an agent from before it only queues, and the notification
then says "Queued". The protocol with the host is unchanged.

`install.sh` adds the right-click entries for the file managers it finds
(run it again after installing another one; `--no-send` skips them,
`--remove-send` takes them away). Their files are on the disc in
`linux/file-manager`:

| File manager | Entry | Installed to | For |
|---|---|---|---|
| GNOME Files (Nautilus) | Scripts > Send to VirtualSlop host | `~/.local/share/nautilus/scripts` | the user who ran install.sh: it reads scripts only from the home folder |
| Caja | the same | `~/.config/caja/scripts` | the same |
| Nemo | Send to VirtualSlop host | `/usr/local/share/nemo/actions` | every user |
| Dolphin (KDE Frameworks 5.85 or later) | Send to VirtualSlop host | `/usr/local/share/kio/servicemenus` | every user |
| Thunar | Send To > VirtualSlop host | `/usr/local/share/Thunar/sendto` (its Send To menu; the user's own custom actions, `uca.xml`, are not touched) | every user |

The entries for every user run the root copy of the agent
(`/usr/local/libexec/vslop-agent/vslop-agent`, the clock service's), which
hands the files to the user's own running agent; a user who has not run
install.sh has none, and is told so. Names reach the agent as arguments,
never through a shell: paths, or URIs where the file manager would damage
a path (Nautilus and Caja drop `%` from arguments, Nemo did not always
quote). Tests: `tests/test_guest_send.sh` (each entry started the way its
file manager does, hostile names, every failure),
`tests/test_guest_install.sh` (placing, updating, removing). Not yet tried
in a real file manager.

**The clipboard on Wayland** (0.7.0). The agent reads the compositor's list
of globals once:

- With data-control (`zwlr_data_control_manager_v1`: KDE, wlroots)
  `wl-paste` runs once a second and `wl-copy` sets the host's text; neither
  opens a window.
- Without it (GNOME) both would open a tiny window that takes the keyboard
  focus: until 0.7.0 an icon blinked in Ubuntu's dock every second. The
  agent is an X11 client of XWayland instead (`clip_x11.h`: no libX11, no
  extra package). GNOME mirrors its clipboard to X11, focused or not. XFIXES
  tells the agent that something was copied; it then asks for the text once,
  and it owns the clipboard for the host's text. No window, no focus change,
  nothing runs while nothing is copied. A text over 4 KB is held for 100 ms
  and dropped when something else is copied meanwhile: GNOME hands over half
  a text then.

The connection goes to the Unix socket of the display in `DISPLAY`, with the
cookie from `XAUTHORITY`, only to a server run by the same user or root. It
is opened when the host has said hello and stays open, so XWayland, which
GNOME starts when the first program needs it, keeps running. When XWayland ends, or is not there,
the agent tries again after 1, 2, 4 ... 16 s and says why once; until then
guest copies do not reach the host (`wl-paste` is not polled), and the
host's text is set with `wl-copy`: one short window per copy. Measured
2027-01-01 in hidden sessions of GNOME Shell 42.9 and 46.0 (Ubuntu 22.04 and
24.04), the focus changes counted by an editor window: before, 10 in 10 s
with nothing copied; now none in 20 s, and none per copy in either
direction. A short text reaches the host 2-5 ms after the copy, 1 MB in
0.3 s.

Neither agent runs or opens a received file; names are cleaned again on
the guest side before use.

## Clock service (Linux, 0.5)

The desktop agent runs as the user and may not set the clock, and a
guest that stood still (a pause, the host asleep, a snapshot load) is
left behind: its kernel never reads the RTC again (owner, 2026-12-23: the
DEV guest 9 hours behind after the host slept overnight). `install.sh`
therefore installs, where systemd runs, a root copy of the agent as
`/usr/local/libexec/vslop-agent/vslop-agent` (not the user's
`~/.local/bin` one: a root service never runs a file the user can
replace) and `vslop-clock.service` running `vslop-agent
--clock-service`; `--no-clock` skips it. The service opens no
virtio-serial port and takes no command; the desktop agent keeps the port
with clipboard, files, addresses and shutdown (logind lets the user at
the seat shut down). Its two jobs:

- **Stood still:** every 10 s it reads the RTC (`/dev/rtc0`; vslop's RTC
  computes the host's wall clock on every read) and the guest's
  `CLOCK_MONOTONIC`. When the RTC moved 3 s or more beyond the monotonic
  clock since the last reading, the guest did not run for that long, and
  the system clock is moved on by what was lost (`clock_adjtime`
  `ADJ_SETOFFSET`, measured at the RTC's second boundary, within about
  10 ms). This works with no one logged in, does not depend on the RTC's
  time zone and leaves NTP's corrections alone (they move the system
  clock, not the RTC).
- **The host's time for the desktop agent:** when `clock_settime()` is
  refused, the agent connects to `/run/vslop-agent/clock.sock` (mode
  0600, owned by the user who ran `install.sh`: the unit's `--clock-user
  UID`; without it only root may; the agent checks with `SO_PEERCRED` that
  root listens) and
  sends 12 bytes, u64 seconds + u32 nanoseconds UTC; the service sets
  that time only when it is within 3 s of the RTC (UTC, or local time
  when `/etc/adjtime` says `LOCAL`), and answers one byte, a REPLY status.
  So a local user can set no time the hardware clock does not already
  say. `vslop-agent clock-ask SECONDS [NANOSECONDS]` sends one by hand.

The unit keeps root's rights to setting the clock: `CapabilityBoundingSet=CAP_SYS_TIME`,
`NoNewPrivileges`, `ProtectSystem=strict`, `ProtectHome`,
`PrivateNetwork`, `RestrictAddressFamilies=AF_UNIX`, `DevicePolicy=closed`
with `/dev/rtc0` read-only. The roadmap's other option, the root service
owning the port and relaying clipboard and files to the user (as the
Windows service does), was not needed for the clock: nothing from the
host reaches root this way. Tests: `tests/test_rtc_linux.sh` (KVM,
Alpine: `clock-ask` from uid 65534 taken, an hour off refused, none
without the service; a snapshot loaded 20 s after it was saved, the
clock right within one check), `tests/test_guest_install.sh` (the unit,
the copy, idempotence, `--no-clock`, no systemd, `--no-root`).

## Service mode (Windows, 0.5)

One binary, three explicit modes: `vslop-agent.exe --service` (the
`vslop-agent-svc` Windows service), `--interactive` (the default, the
`HKLM\...\Run` entry) and `--standalone` (always opens the port
directly). Linux is unchanged; standalone Windows installs keep working.

While the service is installed and running it **owns the virtio-serial
port**: it answers the host's `AGP_INFO_REQ`, `AGP_POWER` (off/restart
only - no general command execution in 0.5) and `AGP_TIME_SET` (still
bounded by `AGP_TIME_MIN..MAX`) itself, so clock sync after resume and
shutdown work with no user logged on. Only clipboard/file frames (plus
the host's HELLO, so the client learns the caps) are relayed to the
interactive agent over the local named pipe `\\.\pipe\vslop-agent`.
The service keeps the host's last HELLO and gives it to an interactive
agent that connects later; when the host goes away it closes the pipe, so
the interactive agent drops a transfer under way and connects again within
a second. A write that is not taken is given up (10 s on the pipe, 30 s on
the port) and the connection made again.

- **Least privilege**: the service runs under its own virtual account
  `NT SERVICE\vslop-agent-svc` (not LocalSystem, not the shared
  LocalService). `install.ps1` (elevated) grants exactly
  `SeShutdownPrivilege` and `SeSystemtimePrivilege` to that one SID via
  LSA and records each grant under `HKLM\SOFTWARE\vslop-tools\SvcRights`
  (`SID|right` lines); `-UninstallAgent` removes them from the recorded
  SIDs only. The service verifies both rights in its token at start and
  reports a missing one by name in its log and in the AGP reply. The
  desktop user's clock grant (above) stays for standalone mode.
- **Local pipe access**: the pipe's DACL gives everything to the service
  SID, read and write to interactive users, and nothing to network logons;
  remote clients are refused (`PIPE_REJECT_REMOTE_CLIENTS`). Clients get no
  `FILE_CREATE_PIPE_INSTANCE`. On connect the service asks the pipe itself
  for the client's session (`GetNamedPipeClientSessionId`) and keeps the
  client only if it is the active console session: never session 0, never
  a Remote Desktop or switched-away session, never anything while there is
  no console session. When the console goes to another session, the client
  is dropped and the pipe made again. A locked console is still the
  console's session, so nothing changes there. Refusals are logged.
  The client's program is not checked: the service's account may not open
  another account's process, and the check would say little, as any program
  in that session can run `vslop-agent send` and read the clipboard.
  The client verifies the **server**: the SCM's own record
  (`QueryServiceStatusEx`) must show `vslop-agent-svc` RUNNING with exactly
  the pipe server's PID, so another program cannot pose as the service by
  taking the pipe's name. It connects with `SECURITY_IDENTIFICATION`: the
  service learns who it is and cannot act as it. A pipe that cannot be
  opened is logged once for each reason.
  (Until 0.7.0 the DACL was to hold the logon SID, looked up with a
  `WTSLogonId` query that Windows does not have: the lookup always failed
  and no agent was ever let in.)
- **No privileged dispatch over the pipe**: only the allow-listed frame
  types (HELLO, CLIP_TEXT, FILE_*, DROP_BEGIN/DROP_END, WIN_WATCH/WIN_LIST) cross it; anything else - including a
  forged INFO/POWER/TIME_SET - is dropped and logged, never dispatched.
  Relay is capped at 16 MiB per direction; overflow drops and counts.
- **Port ACL transaction (fail closed)**: while the service runs, the
  vioserial port's device SDDL grants the service SID instead of `IU`
  (standalone mode: SYSTEM, Administrators and `IU` read/write).
  `install.ps1` reads the current SDDL via setupapi first - a port with
  no SDDL of its own (a fresh one, `ERROR_INVALID_DATA`: vioserial's
  default, SYSTEM and Administrators only) reads as empty; if it cannot
  be read, the port is left unchanged; records the first one it finds
  verbatim per device under `HKLM\SOFTWARE\vslop-tools\PortAcl` (marker
  `PortAclBy`) before changing it, in either mode; applies the new SDDL;
  and verifies the read-back, restoring the previous SDDL on mismatch.
  The setting lives in the device's registry key and Windows applies it
  each time it starts the port, so it holds across reboots; a change takes
  effect at the next restart of Windows. `-UninstallAgent` restores
  exactly the recorded SDDLs (an empty record deletes the port's own
  SDDL). A pipe protocol mismatch alone never reopens the port.
- **Install/upgrade/rollback**: binaries and the Run entry first, the
  service last (delayed autostart), so a failed service install leaves
  the standalone Run-entry agent fully working; the previous binaries
  stay replaceable in place under Program Files (Administrators only).
  The service is made with `New-Service` (the program path with its
  `--service` argument goes to CreateService as it is; one `sc.exe create`
  line broke under Windows PowerShell 5.1's argument quoting), with
  manual start, then `sc.exe config` sets `obj= NT SERVICE\vslop-agent-svc`
  and `start= delayed-auto`; it is started only once `Win32_Service`
  shows exactly that program path and account, never as LocalSystem. A
  service from an earlier run that does not match is made again; one
  that does not verify or does not start is removed, so no service is
  left to take the port at the next boot. `-NoService` installs (or
  falls back to) the Run-entry agent alone.
  `-UninstallAgent` stops and deletes the service, removes the recorded
  service rights and port ACLs, the Run entry and the program.

Tests: `vslop-agent.exe --selftest` (runs under Wine) checks the pipe
allow-list, the SDDL shape, the sessions let in, the relay caps and the
relay over real pipes. `tests/test_agent_svc.sh` runs that and then the
real service and the user's agent end to end with a stand-in for the host
(`tests/test_agent_svc_e2e.c`): files and clipboard both ways, the host
gone and back, the service stopped. Wine has one user and one session:
service rights, LSA grants and the sessions of other users need native
Windows.

## Snapshots

The device has a snapshot section `VSR0` (transport, port state;
optional, so snapshots of machines without `-agent` load as before; a
snapshot without it is refused on a machine with `-agent`). A snapshot is
refused while a file transfer runs, files are queued, or protocol bytes
are buffered in either direction. After a load the host starts a new
session and asks the guest agent for its HELLO (above); a clipboard text
in flight may be lost. KVM test: save and load while idle, then clipboard
both ways.

## Stable since 0.4

The format freeze (docs/ROADMAP_1.0.md): from 0.4 on, every later vslop
and vslop-agent
- keep the message header (`0x5356`, u16 type, u32 length), message types
  1-12 with the bodies, limits, caps bits and REPLY status values above,
  and the virtio-serial port's name `org.virtualslop.agent.0`;
- talk to a peer of every older protocol version: a protocol 1 agent (the
  0.3 guest tools disc) keeps clipboard and files, and the host never asks
  it what its caps do not name; a newer agent talks to an older vslop
  with what that vslop's HELLO offers;
- keep the control port's agent commands (`agent`, `agent ip`, `agent
  shutdown|reboot`, `agent time-sync`, `clipboard`, `clipboard set`,
  `drop`; docs/CONTROL_API.md).

Protocol 3 (0.7.0) added message types 13 and 14, caps bit 128 and
FILE_DONE status 9 under these rules; nothing before them changed.

What may change: new message types (a peer skips one it does not know,
and a protocol 2 agent answers an unknown request with REPLY status 1),
new caps bits (ignored by older peers), new REPLY status values, a higher
version in HELLO. A change to an existing type's body is a new type
instead.

Known quirk: a protocol 1 agent answers nothing to a request (the host
does not send it one, so this only matters to a peer that ignores caps).

## Tests

- `tests/test_agent.sh`: unit tests with ASan+UBSan: the protocol codec
  and name cleaning, the device driven like Linux's virtio_console
  (multiport handshake, port open, data both ways, hostile control
  messages and rings), the host agent end to end over the device (files
  both ways into a temporary folder, clipboard, limits, hostile messages);
  protocol 3: DROP bodies, defused names, batches (order, counts, missing
  and refused files, a reconnect in the middle, an older agent), the
  per-run file cap.
- `tests/test_agent_stream.c` (run by `tests/test_agent.sh`): the
  transport seam on an in-memory transport (session per connection,
  clipboard, files each way through a transport that fills and takes bytes
  again, requests, hostile streams, a transport that claims too much), the
  stream transport on a thread over a socket pair (3 MB to a slow guest,
  1 MB back, close and stop), and the Linux guest agent over vsock on the
  machine itself (hello, a file, the clipboard both ways, reconnect;
  skipped without vsock loopback). Nothing here runs on real Hyper-V.
- `tests/test_agent_wlclip.sh`: the Linux agent's clipboard on Wayland, with
  a made-up compositor, X server, host and wl-clipboard: `wl-paste` is never
  started without data-control (the agent before 0.7.0: 5 times in 5 s),
  copies both ways through X11, also in parts and after XWayland's restart;
  no XWayland or a wrong cookie; `wl-paste` polled with data-control.
  `tests/test_agent.sh` feeds `clip_x11.h` hostile X11 messages under ASan.
- `tests/fuzz/fuzz_agent.c`: the device (control messages, raw rings,
  BAR0) and the host agent behind it (templated messages with fuzzed
  fields, drops, snapshot section round trip).
- `tests/test_agent_linux.sh` (needs /dev/kvm): Alpine's kernel (virtio_console
  is built in) and the static Linux agent in the initrd; clipboard both
  ways and files both ways through the control port, MD5s compared;
  snapshot refused mid-transfer, session going on after a load; a
  `drop` seen by the agent as a batch, a guest's `evil.url` landing as
  `evil.url_`.
