# The control port: a stable API (api 1)

vslop's control port (`-control`) lets a program drive a running VM:
type, point, look at the screen, pause, snapshot, switch off. vslop-manager,
`vslop start/stop/snapshot NAME`, `tools/vslop_ctl.py` and the tests all
use it. Since 0.4 it is a stable API: scripts written against this page
keep working with later vslops ("Stable since 0.4" below says exactly what
is promised). docs/USAGE.md "Remote control" is the user's introduction;
this page is the reference. The code is `src/ctl/control.c`.

## Transport

- **TCP**: `-control [ADDR:]PORT[,token=T]`. 127.0.0.1 unless the owner
  names another address; off loopback a token is required (refused at
  start without one). Without `token=` vslop makes up a random one and
  prints it once ("control: listening on 127.0.0.1:5555, token ...").
- **Local pipe**: `-control pipe:NAME[,token=T]`. Windows: the named pipe
  `\\.\pipe\vslop-NAME`, open to the user vslop runs as, SYSTEM and the
  administrators only. Linux: the AF_UNIX socket
  `$XDG_RUNTIME_DIR/vslop-NAME` (else `/tmp/vslop-UID/vslop-NAME`), mode
  0600, peers of other users refused. `pipe:/full/path` names a socket by
  path. Without `token=` the pipe's access list is the check.
- Both may be given; one session runs at a time. A second client on the
  same listener waits to be accepted; one on the other listener that logs
  in while a session is open gets `ERR busy: another control session is
  open` and is closed.
- The bytes are not encrypted: off this computer, use it only on a network
  you trust (or tunnel it).

## Framing

Lines of UTF-8 text, each ended by `\n` (a `\r` before it is dropped), at
most 4096 bytes; a longer line gets `ERR line longer than 4096 bytes` and
is skipped. A line with a NUL byte gets `ERR NUL byte in the line`. An
empty line gets no reply.

**Login.** With a token, the client's first line is the token: right, and
vslop answers the greeting; wrong (or more than 130 bytes), `ERR auth` and
the connection closes (off loopback, wrong tokens are rate-limited per
address). Without a token (a pipe), vslop sends the greeting as soon as
the client connects. The greeting is

    OK vslop control 1 (help lists the commands)

where `1` is the API version (below). The whole line is fixed for API
version 1: vslop-manager (0.2 to 0.4) compares it byte for byte.

**Replies.** Every command line gets exactly one reply, one of:

    OK [TEXT]\n                 done
    ERR TEXT\n                  not done; TEXT says why
    DATA N [WHAT]\n<N bytes>    done; N bytes follow (N may be 0)

An `OK`/`ERR` line is at most 4096 bytes. `WHAT` says what the bytes
are: `text` (UTF-8 lines, each ending in `\n`), `png W H`/`ppm W H` as
`png 1280x800`. A client reads the first word, then for `DATA` exactly N
more bytes. `nc` works for the line commands.

Commands are lower case and case-sensitive; words are separated by spaces.
A command that takes no arguments refuses one: `ERR NAME takes no
arguments`. An unknown command: `ERR unknown command (try help)`.

**Escapes** in `keys` and `clipboard set`: `\r` `\n` `\t` `\e` (Esc) `\\`
`\xHH` (a byte; with `keys` a UTF-8 sequence types one character). Names
in `snapshot take|restore` use `%XX` for a space, `%` or a line break.

**Machine state.** Commands run while the guest runs, unless said. While
the machine is "crashed" (`-on-crash stop`, the default with `-control`;
`stat`'s first line is `crashed: REASON`) the CPUs stay stopped: `regs`,
`read`, `text`, `screen`, `gdb` and `snapshot save` work, `resume` and
`snapshot load` are refused, `reset` and `poweroff` end it.

## Commands

"Since" is the first release that has the command in this form (0.2.0 was
the first release with a control port; commands that were there are
marked 0.2). The reply column gives the stable part of each reply; the
words after it are for people and may change.

### Session

| Command | Since | Reply |
|---|---|---|
| `help` | 0.2 | `DATA N text`: the list of commands, one form per line (`  FORM  what it does`) |
| `version` | 0.4 | `OK vslop VERSION api N`: vslop's release (`0.4.0`) and this API's version (`1`) |
| `quit` | 0.2 | `OK bye`; the connection closes, the machine runs on |
| `gdb` | 0.2 | stops the machine; from then on this connection speaks GDB's remote serial protocol (`tools/vslop_ctl.py ... gdb-proxy PORT` or `gdb-stdio` for stock gdb). No reply line |

### Screen and input

| Command | Since | Reply |
|---|---|---|
| `screen [png\|ppm]` | 0.2 | `DATA N png WxH` (or `ppm WxH`): the display; text mode as 720x400 |
| `text` | 0.2 | `DATA N text`: the 80x25 text screen, 25 lines (trailing spaces cut, bytes outside 20h-7Eh as `.`); `ERR graphics mode ...` in a graphics mode |
| `screenshot [NAME]` | 0.2 | `OK PATH (WxH)`: a PNG saved in the capture folder (`-capture-dir`; NAME a bare file name, default `vslop-DATE-TIME.png`) |
| `record start [NAME] [fps=N] [size=WxH]` | 0.2 | `OK ...` recording into the capture folder: NAME.avi (MJPEG + PCM), or NAME.mp4 (H.264 + AAC) on Windows |
| `record stop` / `record status` | 0.2 | `OK ...`: the file finished / what it is doing |
| `keys STRING` | 0.2 | `OK typed N`: STRING (exactly one space after `keys`; the rest of the line, spaces included, with the escapes above) typed in the `kbd` layout as fast as the guest takes keys; `ERR keys: ...; typed K of N` if the guest stopped taking them |
| `key NAME [down\|up\|press]` | 0.2 | `OK`: one key: `a`-`z` `0`-`9` `f1`-`f12` `esc` `enter` `tab` `space` `backspace` `shift` `rshift` `ctrl` `rctrl` `alt` `ralt` `win` `menu` `up` `down` `left` `right` `home` `end` `pgup` `pgdn` `insert` `delete` `capslock` and the others in `CTL_KEYS[]`; `press` (the default) is down then up |
| `kbd [us\|fi]` | 0.2 | `OK kbd us\|fi`: shows or sets the layout `keys` and pasting use (as `-kbd`) |
| `mic [on\|off]` | 0.7 | `OK mic on\|off`: shows or switches the sound card's microphone (as `-mic`) until the VM stops; off, the guest records silence and the host's capture device is closed. `ERR ...` without `-audio`. Also with `-engine hcs` (Windows guests) |
| `mouse X Y [BUTTONS [WHEEL]]` | 0.2 | `OK tablet X,Y of WxH` (virtio or USB tablet) or `OK ps2 moved DX,DY` (PS/2, relative); X, Y in screen pixels; BUTTONS bit 0 left, 1 right, 2 middle; WHEEL -127..127 |
| `resize W H` | 0.2 | `OK resize WxH ...`: asks the guest for a W x H display (virtio-gpu only; 640x480 to 3840x2160, W rounded down to a multiple of 8) |
| `monitor` | 0.7 | `OK monitors 1 on 2 off ...`: each monitor (`-monitors`) and whether it is connected |
| `monitor N on\|off` | 0.7 | `OK monitor N on\|off ...`: connects or disconnects monitor N (2 to the VM's number of monitors), as plugging or pulling its cable; monitor 1 cannot be disconnected (`ERR`) |

With `-monitors` (0.7), `screen`, `screenshot`, `resize` and `mouse` take
an optional last word `monitor=N`: that monitor, 1 (the default, as
before) to the VM's number of monitors; another N is `ERR`. `screen` and
`screenshot` answer `ERR` for a monitor the guest does not use yet; `mouse`
on monitor 2-4 needs the tablet, and its X, Y are that monitor's pixels
(the tablet spans every connected monitor as the guest arranged them
when it shows them from one framebuffer, as X11 does, else side by side
in number order). A screenshot NAME may therefore not start with
`monitor=`.

`monitor N off` is what closing monitor N's window does on Windows: the
guest's virtio-gpu driver gets a display-change event and sees that
monitor not enabled (Linux: the connector `Virtual-N` disconnected);
`on` plugs it back, and the guest decides where to put it. The state is
kept in a snapshot. `screen`/`screenshot`/`mouse` with `monitor=N` of a
disconnected monitor answer `ERR`, as for one the guest does not use.

### Power and run state

| Command | Since | Reply |
|---|---|---|
| `reset` | 0.2 | `OK reset` (also `OK reset (was crashed)`, `OK reset when resumed`) |
| `poweroff` | 0.2 | `OK poweroff`; vslop switches the machine off at once and exits (from a crashed machine with a nonzero exit code: 1 on Windows, 2 on Linux) |
| `shutdown [SECONDS]` | 0.2; through the guest agent since 0.4 | `OK ...`: asks the guest agent to shut the guest down, and presses the ACPI power button when no agent can (or 30 s after it agreed if the guest still runs); with SECONDS (1-3600) vslop switches the machine off then if the guest has not |
| `shutdown button [SECONDS]` | 0.4 | the same with the power button alone (0.2 and 0.3's `shutdown`) |
| `pause` | 0.2 | `OK paused` once every CPU has stopped; `ERR not every CPU stopped within 2000 ms (still pausing)` |
| `resume` | 0.2 | `OK resumed`, `OK was not paused`, `OK resuming: retrying the held disk write ...`; `ERR crashed: ...` |
| `savestate` | 0.4 | `OK state saved; switching off ...`: the running state and the disks saved as the disk snapshot "Saved state" (a `-config` VM with a disk it writes), then vslop exits; the next start resumes it |

### Snapshots

| Command | Since | Reply |
|---|---|---|
| `snapshot save NAME` | 0.2 | `OK snapshot saved ...`: the whole machine to NAME, a bare file name in `-snapdir` or the working folder; never replaces a file; needs `pause` first. On a `-config` VM with a disk it writes (0.3): a disk snapshot NAME with the running state |
| `snapshot load NAME` | 0.2 | `OK snapshot loaded (paused; resume to run)`; refused with nothing changed when the machine differs (options, disks, platform); needs `pause` first. On a `-config` VM (0.3): the disk snapshot NAME, disks and machine |
| `snapshot check` | 0.5 | `OK snapshot possible`, or `ERR snapshot not possible now: WHY`: what stands in the way of a snapshot that a moment's wait does not clear (the guest's 3D state, host USB devices; with `-hyperv`, only on a Windows without `WHvGetVirtualProcessorState`, since 0.7), with what to do; no pause needed. With `-nested` it does not look at the CPUs: a guest with VMX/SVM on, on a host that cannot save its hypervisor's state, is refused by `snapshot save` itself (`ERR snapshot save: CPU N has ... on: a hypervisor runs in the guest (nested virtualization) and WHY; ...`) |
| `snapshot take NAME [NOTE]` | 0.3 | `OK ...`: the disk snapshot NAME with the running state (a `-config` VM); pauses for it and runs on if it ran |
| `snapshot restore NAME [KEEP]` | 0.3 | `OK ...`: disks and machine back to NAME; KEEP: the current state is kept as snapshot KEEP first |

### Looking inside

| Command | Since | Reply |
|---|---|---|
| `stat` | 0.2 | `DATA N text`: one fact per line. Stable: the first line is `crashed: REASON` when crashed, then `paused P, N CPU(s), apic A` (P 0 or 1). The other lines (`display: ...`, `disk ...`, `usb: ...`, a device's line when it is there) are for people; lines may be added, and a script should look for a line by its first word |
| `regs` | 0.2 | `DATA N text`: CPU 0's registers, `NAME VALUE` pairs in hex (`rax`...`r15`, `rip`, `rflags`, `cs`...`gs` with `base`, `cr0` `cr2` `cr3` `cr4` `efer`) |
| `read GPA LEN` | 0.2 | `DATA N text`: hex dump of guest-physical memory, 16 bytes a line: `ADDRESS: HH HH ...  ASCII`; GPA in hex, LEN 1-65536 (decimal or 0x hex); `ERR read: ... is not all guest RAM` |
| `debug [FLAGS\|off]` | 0.2 | `OK debug FLAGS`: shows or sets `VSLOP_DEBUG` traces (comma-separated words) on vslop's console. Which words exist is not part of the API |

### Guest agent (-agent)

| Command | Since | Reply |
|---|---|---|
| `agent` | 0.2 | `DATA N text`: connected or not, transfers, recent events (for people); since 0.6 a line `guest clock: not set: REASON` when the last time sent this session could not be set (vslop-manager shows it) |
| `agent ip` | 0.4 | `OK ip IFACE MAC ADDR/PREFIX ...; IFACE ...` on one line (`-` for no MAC); from the agent's last list, renewed for the next ask when older than 10 s |
| `agent shutdown` / `agent reboot` | 0.4 | `OK the guest agent is shutting down\|restarting the guest`; `ERR agent ...: REASON` (no agent, an old agent, refused) |
| `agent time-sync` | 0.4 | `OK guest clock set to the host's` |
| `clipboard` | 0.2 | `DATA N text`: the guest's clipboard text as its agent last sent it; `ERR clipboard: nothing from the guest yet` |
| `clipboard set TEXT` | 0.2 | `OK clipboard sent (N bytes)`: TEXT (escapes as `keys`) onto the guest's clipboard |
| `drop NAME` | 0.2 | `OK queued NAME`: sends file NAME (a bare name in the `-agent-dir` folder) to the guest; refused unless file transfer is on (`-agent-files both` or `to-guest`, off by default since 0.7.0) |

### CD drive

| Command | Since | Reply |
|---|---|---|
| `cdrom` | 0.5 | `OK cdrom NAME` (the disc's file name) or `OK cdrom empty`; `ERR ...` when the machine has no CD drive |
| `cdrom insert tools` | 0.5 | `OK ...`: the bundled guest tools disc (`vslop-tools.iso` beside vslop) into the CD drive |
| `cdrom insert FILE` | 0.5 | `OK ...`: FILE, a bare file name ending in `.iso` in the VM's folder (`-config`) or else the `-snapdir` folder (the working folder by default), into the CD drive. Never a path: a client cannot read other host files through the guest |
| `cdrom eject` | 0.5 | `OK ...`: the drive empty (it stays; the guest sees no disc) |

The drive is the `-cdrom` one, else the `-guest-tools` one (`cdrom insert
tools` prefers the `-guest-tools` drive). No drive is added while the
machine runs: without `-cdrom` or `-guest-tools` every form answers `ERR`.
The disc is opened read-only, as `-cdrom`'s, as a raw image (not a
VirtualBox `.vdi`). The guest sees the change as a real drive reports it:
the next ATAPI command fails once with UNIT ATTENTION (medium may have
changed), GET EVENT STATUS NOTIFICATION reports NewMedia or MediaRemoval,
and with no disc TEST UNIT READY and reads fail with NOT READY (medium not
present). A refused insert leaves the old disc in. Snapshots record which
disc size the drive held: one taken after a change loads only with the
same disc in (`ERR` says which).

### Disks (hot-plug, size)

| Command | Since | Reply |
|---|---|---|
| `disk` | 0.6 | `OK ahci N NAME; N NAME ...`: each AHCI port with a disk or CD drive, its file name, `(hd)` for the boot disk, `(CD)` for a CD drive (`(empty)` without a disc); `OK ahci none`; `OK ahci (no AHCI controller)` |
| `disk attach FILE [bus=ahci]` | 0.6 | `OK disk: FILE on AHCI port N (SIZE MB); kept in vm.cfg`: FILE, a bare file name ending in `.img`, `.raw` or (0.7) `.vhd` or `.vhdx` in the VM's folder (`-config`) or else the `-snapdir` folder, onto the first free AHCI port. Never a path |
| `disk detach N` | 0.6 | `OK disk: FILE off AHCI port N; removed from vm.cfg`: the extra disk on AHCI port N taken off |
| `disk list` | 0.7 | `DATA N text`: every hard disk (no CDs), one line each: `DISK BUS SIZE_MB grow\|fixed NAME` (NAME, the image's file name, is the rest of the line; control characters in it are `?`). After a `fixed` one, `why DISK REASON`. Ignore lines that begin with another word than these |
| `disk grow DISK SIZE` | 0.7 | `OK disk: DISK NAME is N MB (was M MB); ...`: the disk made larger while the guest runs; the text after `;` says whether the guest was told and what is left to do in it. The size it has already: `OK disk: DISK NAME is N MB already`. Else `ERR disk grow: ...`, the disk as it was |

What the guest sees is a SATA hot-plug, as a real controller reports
one: on the port the link comes up (or goes down), PxSERR.DIAG.X and .N
are set and with them PxIS.PCS and PxIS.PRCS (the port interrupt), and
the guest's AHCI driver (Linux `ahci`, Windows `storahci`) resets the
link, reads the signature and IDENTIFY, or drops the device. Ports that
hold no boot disk or CD say they are hot-plug capable (PxCMD.HPCP). The
machine needs an AHCI controller from its start (`-ahci`, or `-bios`,
which has one by default): none is added while it runs.

The image is raw (a VirtualBox `.vdi` is refused: its reader cannot be
closed again), opened for writing; refused: a file that can only be
read, an empty one, one this machine has open already. A detach flushes
the image first and is refused while the port has commands in flight or
the machine is held for a disk (`stat` says why); `-hda`'s disk and CD
drives cannot be detached, `-drive`'s extra disks can. With `-config`,
vslop adds a `disk = FILE,bus=ahci` line to vm.cfg at attach and removes
the line naming that file at detach (written as every vm.cfg change is:
a new file renamed over the old one), so the disk is there at the next
start; the reply ends with `; vm.cfg could not be changed: ...` when it
could not. After an attach or detach, live disk snapshots (`snapshot
take|restore`, `snapshot save|load` of a VM folder) and `savestate`
answer `ERR` until the VM is started again (vm.cfg and snapshots.cfg
name the disks it started with); a machine snapshot from another set of
drives refuses to load, as before.

`disk grow` names the disk as `disk list` does: `hd` is the first hard
disk (`-hda`), whatever its controller; the others are named by their
place: `virtio1`-`virtio3` (`-drive ...,bus=virtio`, in order), `ahciN`
(the port), `ideN` (channel * 2 + drive). `hd` may be named by its place
too (`nvme0`, `virtio0`, `ahci0`, `ide0`). A name holds while the machine
runs. SIZE is the whole new size as `-resize` takes it: a number of MB, or
with `M`, `G` or `T`, at most 16T; never smaller than now.

- The guest is told on NVMe (`hd` with `-hd-bus nvme`: the Namespace
  Attribute Changed event, log page 04h) and virtio-blk (a configuration
  change interrupt with the new capacity). If its driver does not listen,
  or none runs yet, the reply says so: the guest sees the size after a
  rescan or its next start.
- Refused for a SATA (AHCI) or IDE disk: ATA has no way to tell a disk in
  use changed its size, and Linux drops one whose size it finds changed.
  Power off and use `vslop -resize`. An extra AHCI disk can also be
  detached, resized and attached again.
- Refused for a read-only disk, while a snapshot is taken or loaded, while
  the machine is held for a disk (`stat` says why) or crashed, and when
  the image cannot grow or its flush fails (the disk stays as it was).
- The partition and file system in the guest stay as they are: extend them
  there (Windows: Disk Management; Linux: `growpart`, then `resize2fs` or
  the file system's own tool).
- A machine snapshot (`snapshot save`) from before does not load any more:
  the disk has another size (`ERR` says so).
- The reply comes when the image is flushed; other commands and the
  guest's devices wait meanwhile. With `-engine hcs`: `ERR`, not yet.

### CPUs

| Command | Since | Reply |
|---|---|---|
| `cpu` | 0.7 | `DATA N text`, one `KEY VALUE` a line, below; it measures for 0.2 s. Lines may be added |
| `cpu count N` | 0.7 | `OK cpu: N CPUs (was M)...; kept in vm.cfg`: N CPUs, 1 to `max`. `OK cpu: K CPUs now, N asked for: ...` when the guest has not done its part within 3 s, or is paused: the request stands, and a reset or the next start has N. Else `ERR cpu count: ...`, nothing changed |
| `cpu limit PERCENT` | 0.7 | `OK cpu: at most PERCENT% of this computer's CPU time, X.XX of its N logical processors; kept in vm.cfg`; 1 to 100, 100 is no limit |
| `cpu limit off` | 0.7 | `OK cpu: no limit; kept in vm.cfg` |

`cpu`'s lines:

| Line | Meaning |
|---|---|
| `count N` | CPUs the guest has now |
| `asked N` | CPUs asked for: `count` differs while the guest has not acted |
| `max N` | the most there can be (`-max-cpus`; without it `count`) |
| `adding N`, `removing N` | CPUs still to come and to go |
| `refused N` | of those to go, how many the guest said no to |
| `change yes`, `change no REASON` | whether `cpu count` can work now |
| `limit PERCENT` or `limit off` | the limit; `limit-cpus X.XX` then says it in processors |
| `slows 0\|1` | 1: the limit is less than this VM's CPUs could use |
| `host-cpus N` | this computer's logical processors |
| `used-cpus X.XX` | what the guest CPUs use now, in processors |

- **The limit** is a percentage of all of this computer's logical
  processors together, as `-cpu-limit` always was: 25 on 16 of them is 4
  processors' worth. The guest takes no part and is not told. At least 0.1
  processor is given.
- **The count** changes only in a VM started with `-max-cpus` (`max-cpus` in
  vm.cfg), with a Linux guest. The guest is told (ACPI) and switches a CPU
  off before it gives it back; one that does not listen keeps it, and
  vslop takes nothing by force. Windows: docs/CPU_HOTPLUG.md.
- `cpu count` is refused while a snapshot is taken or loaded, while gdb is
  attached and when the machine crashed.
- A snapshot has the CPUs of its moment; loading it gives the VM those. It
  loads only where `-max-cpus` is the same, or missing in both.
- With `-engine hcs`: `ERR`, not yet.
### Memory

| Command | Since | Reply |
|---|---|---|
| `memory` | 0.7 | `OK memory start=N now=N asked=N max=N step=N driver=running\|none`, in MB: what the VM started with (`-m`), has now, was last asked to have, can have at most (`-mem-max`), and the step sizes change in. Then ` fixed: WHY` when it cannot be changed now, or ` note: ...` |
| `memory set SIZE` | 0.7 | `OK memory: N MB asked for (was M MB), K MB now; ...`: the new size, as `-resize` takes it (MB, or with `M`, `G`, `T`), between `start` and `max`, rounded up to a step. Else `ERR memory set: ...`, nothing changed |

- `memory set` answers at once. The guest's driver then makes the change in
  its own time, and may give back less than asked: `now` in `memory` says
  how far it is.
- With `-config`, vslop writes `mem-now = N` to vm.cfg, so the next start
  asks for the same size.
- Without a driver in the guest the size is kept and taken up when one
  starts. Without `-mem-max` there is nothing to change: `ERR`.
- Refused below `start` or above `max`, when the host has not the memory for
  it, while a snapshot is taken or loaded, and when the machine crashed. With
  `-engine hcs`: `ERR`, not yet.
- If the host runs out of memory while the guest takes it, `asked` goes back
  to the size before, and `memory` has a note.

### Host USB devices (USB/IP)

| Command | Since | Reply |
|---|---|---|
| `usb` | 0.2 | `DATA N text`: the attached devices and their state |
| `usb list [HOST[:PORT]]` | 0.2 | `DATA N text`: the devices a USB/IP server shares (default 127.0.0.1:3240) |
| `usb attach ID [HOST[:PORT]]` | 0.2 | `OK ...`: plugs the device with bus ID ID into the guest |
| `usb detach ID` | 0.2 | `OK ...`: unplugs it |

### Network

| Command | Since | Reply |
|---|---|---|
| `capture start [CARD] [NAME]` | 0.4 | `OK ...`: every frame of card CARD (0-3, default 0) into NAME (a bare file name in the capture folder, default `vslop-DATE-TIME.pcap`), pcap format |
| `capture stop [CARD]` | 0.4 | `OK ...` |
| `dns reload [CARD]` | 0.4 | `OK ...`: the `dns-hosts=` files read again (default every card's); a file that does not parse leaves the old entries in use (`ERR ...`) |
| `dns log [CARD] [N]` | 0.4 | `DATA N text`: the last N (1-32, default 10) DNS queries of card CARD with `dns-log` on, one per line as the log file has them |
| `nic` | 0.7 | `OK nic 0 virtio-net, NAT, link up; 1 e1000e, internal network, link down`: each card (0-3), its model and backend, whether its cable is in; `OK nic none` |
| `nic N link on\|off` | 0.7 | `OK card N (...): cable plugged in` / `pulled out` (or `... already`): card N's cable in or out; the guest sees the link come and go, and no frames move while it is out (docs/USAGE.md "Network cable") |

## Versions

The API version is the number in the greeting and in `version`'s reply:
`1` since the control port exists (0.2). It goes up only when a command
that exists changes its form or meaning in a way a script would notice;
until then everything below holds. A script that needs a command added
later asks `version` (an older vslop answers `ERR unknown command`: that
is api 1 before 0.4).

`vslop -check-args` (vslop-manager's import of a command line) prints
`vslop-check 1 VERSION` first; its `1` is that output's own version.

## Stable since 0.4

From 0.4 on, every later vslop keeps, for API version 1:
- the transports, the login, the greeting line and the
  framing above (`OK`/`ERR`/`DATA N`, one reply per command, the limits);
- every command in the tables above, with the arguments shown, and the
  stable part of each reply: the first word, and the words the table
  names (`OK typed N`, `DATA N png WxH`, `stat`'s first lines, `agent
  ip`'s line, `version`'s);
- what a command does.

What may change without a new API version:
- new commands, and new optional arguments at the end of a command;
- new words at the end of an `OK` line, new lines in `stat`, `agent`,
  `usb` and `help`;
- the human text of an `ERR` line and the words the tables do not name
  (a script tests `ERR`, not its message);
- the `debug` words, and which keys `key` knows beyond those listed.

What is not part of the API: the GDB protocol after `gdb` (that is GDB's),
the bytes of `screen`'s image beyond being a PNG or PPM of the display,
and the timing of replies.

A change outside these rules raises the API version, keeps the old form
working where it can, and is listed in CHANGELOG.md.

## Known quirks (kept for compatibility)

- `keys` takes the rest of the line after exactly one space, so a second
  space is typed; every other command splits words at spaces.
- `snapshot save|load NAME` means two things: a plain machine state file
  in `-snapdir`, or, on a `-config` VM with a disk it writes, a disk
  snapshot with the running state (0.3). `snapshot take|restore` always
  mean the second.
- `stat` mixes facts for scripts (its first lines) with lines for people.
- `pause` answers `OK paused` only once every CPU has stopped; after
  `ERR not every CPU stopped ...` the pause still goes on, and a second
  `pause` checks again.
- `text` shows only the 80x25 text screen; graphics modes need `screen`.
- The greeting says `control 1` and `version` says `api 1`: the same
  number. The greeting cannot carry more (the manager compares it whole):
  `version` is where new facts go.
