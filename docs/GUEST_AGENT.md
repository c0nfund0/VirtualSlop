# Guest agent: clipboard and file transfer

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
- `-agent-files both|to-guest|from-guest|off` (default both).

## Protocol (src/ctl/agent_proto.h)

A byte stream of messages. Each message: an 8-byte header, little-endian:
`u16 magic 0x5356 ("VS")`, `u16 type`, `u32 body length`, then the body.
Bodies are at most `AGP_BODY_MAX` (1 MiB + 16). A bad magic, an unknown
length or a malformed body ends the session: the receiver drops everything
until the guest closes and reopens the port (the host) or reconnects (the
guest). Types:

| type | name        | body                                                   | direction |
|------|-------------|--------------------------------------------------------|-----------|
| 1    | HELLO       | u16 version (1), u16 flags, u32 caps, name (<= 64)     | both      |
| 2    | CLIP_TEXT   | UTF-8 text, no NUL, <= 1 MiB                           | both      |
| 3    | FILE_START  | u32 id, u32 0, u64 size, UTF-8 name (1..255 bytes)     | sender    |
| 4    | FILE_DATA   | u32 id, data (1..64 KiB)                               | sender    |
| 5    | FILE_END    | u32 id                                                 | sender    |
| 6    | FILE_DONE   | u32 id, u32 status (0 ok, else AGP_E_*)                | receiver  |
| 7    | FILE_CANCEL | u32 id                                                 | sender    |

HELLO: the host sends one with flag 1 (`AGP_HELLO_REQUEST`) when its
session starts - the guest opened the port, or a snapshot was loaded - and
the guest agent answers with its own; the host answers a guest's HELLO
with flag 0. The session counts as up once the host has the guest's HELLO
(a guest agent that connects first just sends it unasked).

caps: 1 clipboard to guest, 2 clipboard from guest, 4 files to guest,
8 files from guest. The host's HELLO says what the owner allows
(`-agent-clip`, `-agent-files`); the guest's what it can do. Unknown
message types with a well-formed header are skipped (later versions may
add some); unknown caps bits are ignored.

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
  `SDL_DROPFILE`): each dropped file is queued (at most 64); folders are
  refused. In the guest the files land in `Downloads\vslop` (Windows; the
  agent opens that folder once per batch) or `~/Downloads/vslop` (Linux).
- **Files from the guest** ("drag out"): real drag-out needs the guest
  agent to catch a drag leaving the guest's screen and the host to start
  an OLE drag of a file that does not exist yet; VirtualBox needs a
  kernel-mode helper for it and it is still unreliable there. Done
  instead: in the guest, Explorer's "Send to > VirtualSlop host" (Windows)
  or `vslop-agent send FILE...` / the file manager's script entry (Linux)
  send files to the host's `-agent-dir` folder; the Windows window's title
  menu has "Open received files", which opens that folder in Explorer
  (from where they can be dragged anywhere).
- **Budgets**: one incoming file at a time, at most 16 GiB per file and
  64 GiB per run, and never with less than 2 GiB left free on the disk;
  the guest's half-written file is deleted on any error, cancel, session
  end or reset. 2 MiB of queued output, 1 MiB clipboard.

Control port (for scripts and agents without a GUI):
- `agent`: whether the guest agent is connected, its name and caps, the
  transfers going on and the last files received.
- `clipboard`: the last text the guest sent (DATA); `clipboard set TEXT`
  sends TEXT (with `keys`' escapes) to the guest as if copied on the host.
- `drop NAME`: send `-agent-dir`/NAME (a bare name) to the guest.

## Guest agents (tools/guest-agent/)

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
  uid checked). Clipboard through `wl-paste`/`wl-copy` when
  `WAYLAND_DISPLAY` is set (on Ubuntu 24.04's GNOME on Wayland, `xclip`
  through XWayland did not work: 2026-12-19, WHP), else `xclip` (X11),
  polled once a second; `--clip file:PATH` uses a plain file instead
  (tests, consoles). `vslop-agent status` asks the running agent whether
  it is connected (exit 0), or why not (exit 3; 1 = not running).
  The disc's `linux/install.sh` (run as the desktop user) does the whole
  set-up, idempotent: one sudo call installs the session's clipboard tool
  (wl-clipboard or xclip; apt-get, dnf, zypper, pacman or apk) and writes
  `/etc/udev/rules.d/70-vslop-agent.rules`
  (`KERNEL=="vport*", ATTR{name}=="org.virtualslop.agent.0", TAG+="uaccess"`:
  the user at the seat gets the port, as for sound cards), then
  `udevadm control --reload` and `udevadm trigger --action=change
  --subsystem-match=virtio-ports` (that form applied the ACL at once);
  copies the agent to `~/.local/bin` (built from the disc's `linux/src`
  with cc if the static binary does not run), adds
  `~/.config/autostart/vslop-agent.desktop`, starts it and waits for
  `status`. It says clearly when the VM has no agent port (vslop started
  without `-agent`). `--no-packages`, `--no-root` (print the root
  commands), `--no-start`. Test: `tests/test_guest_install.sh` (fake
  root and HOME, stubbed sudo/apt-get/udevadm, a pty as the port).

Neither agent runs or opens a received file; names are cleaned again on
the guest side before use.

## Snapshots

The device has a snapshot section `VSR0` (transport, port state;
optional, so snapshots of machines without `-agent` load as before; a
snapshot without it is refused on a machine with `-agent`). A snapshot is
refused while a file transfer runs, files are queued, or protocol bytes
are buffered in either direction. After a load the host starts a new
session and asks the guest agent for its HELLO (above); a clipboard text
in flight may be lost. KVM test: save and load while idle, then clipboard
both ways.

## Tests

- `tests/test_agent.sh`: unit tests with ASan+UBSan: the protocol codec
  and name cleaning, the device driven like Linux's virtio_console
  (multiport handshake, port open, data both ways, hostile control
  messages and rings), the host agent end to end over the device (files
  both ways into a temporary folder, clipboard, limits, hostile messages).
- `tests/fuzz/fuzz_agent.c`: the device (control messages, raw rings,
  BAR0) and the host agent behind it (templated messages with fuzzed
  fields, drops, snapshot section round trip).
- `tests/test_agent_linux.sh` (needs /dev/kvm): Alpine's kernel (virtio_console
  is built in) and the static Linux agent in the initrd; clipboard both
  ways and files both ways through the control port, MD5s compared;
  snapshot refused mid-transfer, session going on after a load.
