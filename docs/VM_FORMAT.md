# The vslop VM format (format 2)

A vslop VM is **one folder** holding **one text file**, `vm.cfg`, and the
files the VM owns. The manager keeps its VMs in
`%USERPROFILE%\vslop VMs\NAME\`; vslop itself starts any of them with
`vslop -config "...\NAME\vm.cfg"`. Nothing about a VM lives anywhere else:
no registry, no global media list, no hidden state.

```
vslop VMs\
  Windows 11\
    vm.cfg            the VM: settings and devices (this document)
    manager.cfg       the manager's own extras for it (debug flags, extra options)
    labels.cfg        its group and tags in the manager (0.6; below)
    disk.vdi          its disk(s), unless vm.cfg points elsewhere
    tpm.state         the TPM's permanent state (-tpm)
    efivars.fd        UEFI variables: boot entries, Secure Boot keys (-bios-vars)
    snapshots\        machine snapshots (snapdir)
    console.log       the last run's output (the manager writes it)
```

## The file

UTF-8 text (a BOM is allowed), one setting per line, `key = value`, `key
value` or a bare `key` for a switch (`usb`, also `usb = on/off`). `#`
starts a comment **only at the start of a line**, so values (paths) may
hold `#`, spaces and any character. A value in double quotes keeps
leading and trailing spaces. Lines end in LF or CRLF. Keys are vslop's
command-line options without the dash: anything a line says, a command
line could say, so a VM file can do nothing the command line cannot, and
`vslop -config vm.cfg -m 4096` overrides the file from the command line
(the last value wins; `disk`/`net`/`share` lines add devices).

Relative paths are relative to the folder holding `vm.cfg`, which is what
makes a VM folder portable: copy or move the folder, and the VM comes
along. Absolute paths (`D:\iso\x.iso`, `/srv/x.img`) stay as they are, so a
VM can use a disk where it already lies (an imported VirtualBox disk, a
shared ISO folder) without copying it.

**What vslop-manager writes.** Each time the manager saves a VM (New VM,
Settings, the imports, `vslop set`), every path that lies inside the VM's
folder is written relative to it, with `/` between the parts (vslop reads
`/` on Windows and Linux alike): `hda = disk.vdi`, `disk =
file=Snapshots/{...}.vdi`, `tpm = tpm.state`, `bios-vars = efivars.fd`,
`share = x=exchange`. A path outside the folder (a shared ISO folder, a
VirtualBox disk where it lies) stays absolute. A path with a `.` or `..`
part, or a `:` after the drive (an NTFS stream), is never rewritten.

**A VM folder moved with absolute paths.** A VM saved by an older manager
may still name its files by absolute paths (`G:\VSlopVM\DEV\DEV.vbox`).
When such a VM is started from the manager and a path is missing, the
manager looks for the same file inside the VM's folder now - the part
after a folder called as the VM's folder is now, else every tail of the
path, longest first - and only inside that folder (no `..`, and no link,
junction or other reparse point on the way). Each file found is written
relative to the folder; the old `vm.cfg` is kept as `vm.cfg.bak`, the
start says what changed (a message, and the first line of `console.log`).
Paths that still exist, or whose file is not in the folder, are left as
they are. A `.vbox` given as the disk is repaired the same way by vslop
itself, see "Why not VirtualBox's .vbox".

**The firmware that comes with vslop: `bundled:NAME`.** `bios` and
`bios-vars-from` may say `bundled:OVMF_CODE.fd` instead of a path: the
firmware file shipped next to vslop (the Windows zip) or in its
`firmware/` folder (the Linux tarball). A VM made that way keeps working
when a new vslop version is unpacked into a new folder and the old one is
deleted. Only the shipped names are taken - `OVMF.fd`, `OVMF_CODE.fd`,
`OVMF_VARS.fd`, `OVMF_VARS_4M.ms.fd` - never a path (`bundled:../x` is
refused), so the word cannot lead out of vslop's folder. The manager writes
`bundled:NAME` whenever the firmware chosen is one of those files next to
vslop-manager.exe, and at start turns a missing firmware file of an older
vslop's folder (`C:\Users\me\Downloads\vslop-0.5\OVMF_CODE.fd`) into
`bundled:OVMF_CODE.fd` when the bundled file is there. OVMF keeps its
variable store's layout, so an existing `efivars.fd` works with the newer
firmware.

Limits (the file is untrusted input; `src/core/vslop_config.c`): 64 KB,
4096 bytes per line, 256 settings, valid UTF-8, no control characters
except tabs. `config` and `create` are not keys (no recursion, no file
creation).

## Example

```
# Windows 11 for testing
format = 2
name   = Windows 11
uuid   = 6f1c2a90-4be3-4a5e-9d0c-1b2c3d4e5f60
os     = windows11
icon   = windows
note   = Test machine for the Windows 11 23H2 driver builds.
note   = Uses the shared ISO folder on D:.

m      = 8192
smp    = 4
bios   = bundled:OVMF_CODE.fd
bios-vars = efivars.fd
tpm    = tpm.state
usb

disk   = disk.vdi,bus=ahci
disk   = file=D:\iso\Win11 23H2.iso,media=cdrom
disk   = data.vdi,bus=virtio

net    = user,model=virtio
net    = user,host,model=e1000e

share  = docs=C:\Users\me\Documents,ro
share  = build=D:\build,uid=1000,gid=1000

vnc    = 5901
snapdir = snapshots
control = 5555,token=k3j4h5g6
```

## Keys

### Identity (format 2)

| Key | Value | Meaning |
|---|---|---|
| `format` | `2` | The file's format. Absent or `1`: the older vm.cfg, read the same way. A number higher than this vslop knows is refused ("written by a newer vslop") instead of half-read. |
| `name` | text | The VM's display name (the folder name is its identity in the manager). |
| `uuid` | `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` | The machine's SMBIOS UUID (`-uuid`): Windows activation and licensing tie to it, so it stays fixed for a VM's life. The manager makes one for every new or imported VM. |
| `os` | `windows11`, `linux`, `linux-secure`, `other` | The preset the manager made it from. |
| `icon` | `windows`, `linux`, `dos`, `other` | The icon the manager shows. Optional; default from `os`. |
| `note` | text | One line of the VM's description; repeat for more lines. Shown in the manager's details pane. |

`name`, `os`, `icon` and `note` describe the VM; vslop reads and ignores
them.

### Devices

| Key | Value | Meaning |
|---|---|---|
| `disk` (or `drive`) | `FILE[,bus=ide\|ahci\|virtio][,media=disk\|cdrom][,ro]`, or `file=FILE` first | One disk or CD (`-drive`), up to 8. Repeat for more. The first disk is the boot disk (`-hda`), the first CD the boot CD (`-cdrom`); the rest go to free AHCI ports, IDE positions or virtio-blk devices of their own. Options may also come before `file=` (`bus=ahci,ro,file=x.img`). A file name may contain commas; only known options are taken off its end. A disk attached to the running VM (0.6, `disk attach`) is added by vslop as `disk = NAME,bus=ahci` at the end of the file, and the line naming it removed at `disk detach`; the rest of the file is kept as it was. |
| `net` | `internal=NAME[,...]`, or `user[,host][,restrict=internet\|hostonly\|isolated][,model=virtio\|e1000e][,mac=XX:XX:XX:XX:XX:XX][,capture=FILE[,capture-max=MB]][,dns-hosts=FILE][,dns=sinkhole:IP][,dns-log[=FILE][,dns-log-max=MB]][,redirect=IP:PORT-HOSTPORT]...[,ipv6=on\|off]` or `none` (`mac=`, `ipv6=`: 0.4) | One network card. The first `net` line is card 0 (`-net`, 10.0.2.15), each further line one more card (`-nic`) with a NAT of its own (10.0.3.15, 10.0.4.15, ...), up to 4. `restrict=hostonly` and `restrict=isolated` (0.4): this computer only, or no network at all (docs/USAGE.md). `capture=FILE` (0.4): a pcap file of the card's frames; FILE relative to the VM's folder and inside it (an absolute path or `..` is refused), no commas; `capture-max` in MB, 1-1048576 (default 1024). DNS control (0.4, docs/USAGE.md): `dns-hosts=FILE` a hosts file, `dns=sinkhole:IP` (IPv4 or IPv6, at most one of each), `dns-log` (the capture folder's file) or `dns-log=FILE`, `dns-log-max` 1-4096 MB, `redirect=IP:PORT-HOSTPORT` up to 16; every FILE (`capture=`, `dns-hosts=`, `dns-log=`) relative to the VM's folder and inside it, no commas. `ipv6=off` (0.4): no IPv6 in the NAT (default `on`; docs/USAGE.md "IPv6"). `internal=NAME[,model=virtio\|e1000e][,mac=...][,capture=FILE[,capture-max=MB]]` (0.4): the card is on internal network NAME instead of a NAT (docs/USAGE.md "Internal networks"): NAME 1-32 letters, digits, `-`, `_`, `.` (not first or last), not a Windows device name; only `model=`, `mac=` and `capture=` beside it. `bridge,ifname=NAME[,model=...][,mac=...][,capture=FILE[,capture-max=MB]]` (0.6): the card on a host TAP adapter bridged with the LAN (docs/BRIDGED_NET.md); NAME 1-63 letters, digits, spaces, `-`, `_`, `.`, `:`, `{`, `}`. `rate=`, `rate-in=`, `rate-out=` (0.6) on any card: its bandwidth limit, bits a second with k/M/G, 64k-100G. These values are stable from 0.4 on (bridge and rate from 0.6). |
| `share` | `TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N]` | A shared folder (virtio-fs, `-share`), up to 8. |
| `vnc` | `[ADDR:]PORT[,password=FILE]` | A VNC server on the VM's screen (`-vnc`; 127.0.0.1 unless an address and a password are both given). |
| `usb-device` | `VID:PID[,serial=S][,server=127.0.0.1[:PORT]]` | A USB device of this computer, shared by usbipd-win (Windows) or usbipd (Linux), named by what it is rather than by the port it is plugged into. VID and PID are 4 hex digits each; the serial (printable ASCII without space, `,` `=` `"` `\` `&`, at most 63) picks one of two identical devices. The server must be this computer (default 127.0.0.1:3240). vslop-manager and `vslop start NAME` look the device up at each start and pass its current bus ID as `-usbdev`; one that is not plugged in, not shared, or matches more than one device is left out with a note. `vslop -config vm.cfg` alone ignores these lines. |
| `usbdev` | `[usbip:HOST[:PORT],busid=]ID` | vslop's own `-usbdev`: the device on bus ID `ID` (it changes when the device moves to another port), on any USB/IP server the owner names. |
| `hda`, `cdrom`, `fda`, `hd-bus`, `ahci`, `ide` | as on the command line | Format 1's way to name the boot disk and CD; still read. |

At most 4 `usb-device` and `usbdev` lines together (vslop attaches up to 4
host USB devices; docs/USB_PASSTHROUGH.md). A VirtualBox import turns each
active USB device filter that names one exact vendor and product ID (and
optionally a serial) into a `usb-device` line.

### Everything else

Every other key is the command-line option of the same name: `m`, `smp`,
`bios`, `bios-vars`, `bios-vars-from`, `tpm`, `usb`, `nested`, `hyperv`, `kbd`,
`rtc`, `vga`, `boot`, `audio`, `mic` (0.7: `on`; no line means off), `agent`, `rng`, `virtio-input`, `profile`,
`control`, `serial`, `snapdir`, `werror`, `disk-reserve`, `on-crash`, `menu`, `host-key` (0.4.3),
`x2apic` (0.7: on by default; the manager writes `x2apic = off` only when
its x2APIC box is unticked, so a vm.cfg without the line means on),
`priority` and `cpu-limit` (0.6.4: the guest CPUs' threads' priority,
Windows only, and a CPU cap, from 0.7 on Linux too; the manager writes no
line for Automatic and for no limit), `max-cpus` (0.7: the CPU count can
change while a Linux guest runs, up to this; no line: it is fixed), `tpm-protect` (0.6.5, Windows: `user` encrypts the TPM's
state for the Windows user with DPAPI, bound to `uuid`; the manager
writes the line only when its Security box is ticked, so no line means
`none`; docs/USAGE.md "Encrypting the TPM's state"), `monitors` (0.7:
1-4; the manager writes the line only for 2-4, so no line means one
monitor), ...
(the list is `cfg_opts[]` in `src/core/vslop_config.h`; `docs/USAGE.md`
explains each option). Paths in `bios`, `bios-vars`, `tpm`, `snapdir`,
`kernel`, `initrd`, `agent-dir`, `disk`, `share` are
relative to the folder. `guest-tools` is a switch since 0.7.0 (`on`: the
`vslop-tools.iso` next to vslop); a path there, as older managers wrote,
is read as `on`.

## labels.cfg: the group and tags (vslop-manager 0.6)

The manager's group and tags of a VM (Settings > General) live in a file
of their own, because vm.cfg and manager.cfg cannot take a new key: vslop
and every manager before 0.6 stop at a key they do not know in vm.cfg,
and an older manager that cannot read manager.cfg drops its debug and
extra options. Nothing but vslop-manager 0.6 and later (and `vslop show`,
`vslop list --json`) ever opens labels.cfg, so a VM with a group still
starts in vslop 0.5 and loads in manager 0.5 exactly as before
(`tests/test_compat.sh` checks it). `vslop clone` copies it.

    # vslop-manager's group and tags for this VM (not vslop options)
    format = 1
    group = Lab VMs
    tag = ci
    tag = windows

- Read with vslop's config lexer (UTF-8, no control characters), at
  most 8 KB. `group` once (at most 48 bytes), `tag` once per tag (at most
  16, 32 bytes each). Names are trimmed and each run of spaces becomes
  one; a control character, an invisible one (U+200B-U+200F, direction
  overrides U+202A-U+202E and U+2066-U+2069, U+FEFF and the like) or a
  comma in a tag is refused. Tags are compared without ASCII case.
- A key this manager does not know is ignored (later managers may add
  some). `format` above 1, or a line that breaks the rules: the labels
  are shown as far as they read, the reason is shown, and the manager
  never writes over the file.
- No group and no tags: the manager removes the file. Written the way
  vm.cfg is (a temporary `labels.cfg.new`, then renamed over it).
- Code: `src/manager_labels.h`; `tests/test_manager.c` (rules, hostile
  and random files), fuzz target `config` (bit 7 of the first byte).

## snapshots.cfg: disk snapshots

`vslop -snapshot VM take` (docs/USAGE.md "Disk snapshots") writes
`snapshots.cfg` next to vm.cfg; vm.cfg itself never changes. The same
lexer reads it, with larger limits (512 KB, 8192 settings). It is written
whole to a new file and renamed over the old one, so it is either the old
or the new list. vslop writes it; do not edit it by hand (vslop checks it
in full and refuses a damaged one).

    format = 2
    disk = disk.img                        # one per writable disk, vm.cfg's path
    image = 1,0,raw,{1a2b...},67108864,1734600000,9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08,disk.img
    image = 2,1,vdi,{3c4d...},0,0,-,Snapshots/{3c4d...}.vdi
    current = 1                            # the snapshot the current state builds on
    top = 2                                # the image the VM runs on, per disk
    snapshot = 1
    parent = 0
    name = Before the update
    time = 2026-12-19 10:00:00
    note = first line                      # repeat for more lines
    images = 1                             # the frozen image, per disk

- vslop writes `format = 2` only when a raw base carries a hash; a
  VDI-only tree, or one whose raw bases have none, is written as
  `format = 1`, so a 0.4 vslop reads it unchanged.
- `image = ID,PARENT,raw|vdi,{UUID},SIZE,MTIME,HASH,PATH` (format 2, 0.5;
  format 1, 0.4 and older, has no HASH field and is still read as it was):
  every image file of the chain. A raw base has a UUID only here, and its
  size, modification time and content hash as they were when it was
  frozen. HASH is the SHA-256 of the whole raw file as 64 lowercase hex
  digits, or `-` when there is none (a VDI image always `-`; a raw image
  carried over from a format 1 list, or one whose delete-merge is still
  pending). The check at start: the size must match; then, when HASH is
  present, the modification time is only the fast path - if it still
  matches, the file is not read again; if it does not (a VM folder copied
  without file times, or a changed file), the whole file is hashed and
  compared, so a byte-identical copy passes and any changed byte -
  including one in the middle with a new time - is refused, as is a file
  that cannot be read. Without HASH (format 1) the check is size and
  modification time, exactly as 0.4. A VDI's UUID is the one in its
  header. An image with a parent is always `Snapshots/{UUID}.vdi` (its
  own UUID), a raw image is one of the `disk` lines, and vslop opens a
  listed file only when it is inside the VM folder (links followed) or
  one of vm.cfg's disks - which may be anywhere (SECURITY.md AUD-02,
  AUD-03). HASH is recorded when a raw base is frozen (take) and
  refreshed when a delete merges into it (delete, repair); a linked
  clone's base record carries the source's HASH unchanged.
  Limitation: the modification time is the fast path, so an edit that
  also restores the recorded time is not detected (format 1 had the same
  property); the hash catches every change whose time differs, which
  includes copies of the folder that do not keep file times.
- `drop = ID`, `pending = take|cleanup|delete N|combine 1|combine 2|merge-disk ID`: an
  operation that was cut off; the next one (or `repair`) finishes it.
  Each form is matched whole (`delete N` and `merge-disk ID`: digits
  only, no leading zero, nothing after them); any other value is only a
  cleanup (the `drop` files go, nothing else changes), so no state is
  read as another.
  `combine 1` and `combine 2` (0.7, `vslop -snapshot VM combine`): new
  images `BASE.vslop-combine` next to each disk's base - the disks in use
  and the disks set aside (below) - were being written
  (repair deletes them; nothing else had changed), or were being renamed
  over the bases (repair renames the ones left and finishes the combine;
  a raw base's size, time and hash are `0,0,-` meanwhile: it is about to
  change). A combined VDI base keeps its UUID and modification UUID, so
  the images above it still open while `combine 2` is pending. vslop 0.6
  and older read these lines; their repair clears them without finishing
  (a `BASE.vslop-combine` may be left; the current state is kept).
- Disks set aside (0.7, `vslop -snapshot VM detach-disk DISK keep`; a
  disk taken out of vm.cfg whose snapshots are kept):

      aside = data.vdi                       # one per disk set aside, as vm.cfg named it
      aside-top = 7                          # per disk set aside: the image it last ran on
      ...
      images = 3                             # per snapshot, the disks in use
      aside-images = 5                       # per snapshot, the disks set aside: its image, 0 = none

  The disk leaves the `disk` lines (and `top`, `images`); its images stay
  listed and are never written, deleted or opened by take, restore or
  delete. `aside`/`aside-top` come before the first snapshot, `aside-top`
  and `aside-images` name one image per `aside` line, a nonzero image is
  on that disk's chain below its `aside-top`. `detach-disk DISK merge`
  sets a disk aside without snapshot images while it merges its chain
  into its base (`pending = merge-disk ID`, ID the base's image), then
  removes the `aside` line; with no disk left in use (`disk` lines none,
  no snapshots) the file holds only that until the merge ends. A raw base
  of a disk set aside outside the VM folder is opened only when the user
  names its path (`detach-disk PATH merge`): vm.cfg no longer names it.
  `combine` (every snapshot goes) writes each disk set aside into one
  image at its base's path too, in the same `combine 1`/`combine 2`
  steps; its commit removes the `aside` lines and the base's image line
  (the file is the disk's own again, writable). A combine is refused,
  before anything changes, while a disk set aside lies outside the VM
  folder: `detach-disk PATH merge` first.
  **Why new keys, not comments:** a disk set aside in comment lines would
  be read by an older vslop, which would then write the list back
  without them and lose the disk's snapshots (its images left
  unreferenced). With keys, the lines appear only while a disk is set
  aside (every other file stays as before), and a vslop older than 0.7
  stops at `aside` with its line number - the refusal this format
  intends for keys it does not know - and changes nothing; the snapshots
  are there again for a vslop that reads them. The file stays `format =
  1` or `2` as before (the keys 0.3 and 0.4 added were handled the same
  way).
- `state = Snapshots/{UUID}.state` per snapshot: a snapshot of the running
  VM (0.3, the control port's `snapshot save NAME` on a `-config` VM): the
  machine state file taken with the disks (src/core/vslop_snap.h; its
  section DSN0 names this snapshot). Only that form, inside the folder,
  is used; a restore of the VM powered off ignores it (a cold start from
  the snapshot's disks). A state file no snapshot names is deleted by the
  next operation's cleanup.
- Save state (0.4): the snapshot named `Saved state` that the control
  port's `savestate` takes (with a `state` line) before vslop switches
  off. At the next start, when it is the current snapshot, has no later
  one and its images are empty, its state file is renamed
  `Snapshots/resume-ID-{UUID}.state` (ID the snapshot's number, {UUID}
  its state file's), the snapshot is deleted, and the machine loads that
  file before it runs and deletes it. A `resume-...` file found at a
  start (a start cut off between those steps) is resumed from. The rest
  of the format is unchanged; a vslop older than 0.4 sees `Saved state` as
  an ordinary snapshot.
- `linked = 1` in a snapshot (0.4): a linked clone's base (`vslop clone
  --linked`). Its images are another VM's (the `disk` lines and their
  images name them by full path); vslop never deletes that snapshot nor
  merges into its images. A vslop older than 0.4 refuses the file.
- `linked-clones.cfg` (0.4), in the source VM's folder: `format = 1`,
  then one line `clone = SNAPSHOT_ID,FOLDER` per linked clone (exactly
  these spaces: vslop writes the file), FOLDER the clone's
  folder name next to this VM's folder (no path, not starting with a
  dot); `#` lines are comments. While FOLDER has a vm.cfg, that snapshot
  is kept (no delete, no restore) and so is every snapshot its images
  build on; a line whose folder has no vm.cfg is ignored and dropped at
  the next linked clone. Read as untrusted: at most 64 lines of records
  and 64 KB; a file that does not read refuses every snapshot delete and
  restore of the VM until it is fixed or removed.
- Limits: 9 disks, 200 snapshots, 2048 images, a chain at most 60 images
  deep, names 100 bytes, a note 2000 bytes. Checked: every reference
  exists, no loops, a raw image only at the bottom, unique UUIDs and
  names, each disk's chain ends at that disk, a snapshot's images are
  below the current ones.

## Machine state files

`snapshot save NAME` (the control port), a live snapshot's
`Snapshots/{UUID}.state`, and save state's `Snapshots/resume-ID-{UUID}.state`
are one format (`src/core/snap_fmt.h`, `src/core/vslop_snap.h`): a header
(`VSNP`, format number 5, the RAM's sizes), then tagged sections, each
`u32 tag, u64 length, body`, little-endian: the RAM, every CPU (`CPU0`,
one per vCPU), every device (`PIC0`, `PIT0`, ... `RNG0`). The last
character of a tag is the section's own version. A section this vslop does
not know is skipped; a device's section added after format 5 was set
(virtio-serial, virtio-input, virtio-blk, HD Audio, the network cards,
`-drive`, a live snapshot's link, virtio-rng, virtio-mem) is optional, so an older
file without it loads when the machine can do without (the device starts
as at power-on, or the load is refused with the reason). `VMM0`
(virtio-mem) is there with `-mem-max` only, and `HRM0`, right after the
RAM, only when the guest had been given memory above `-m`: which blocks,
then their contents. Such a file needs the same `-m` and `-mem-max`. The CPU sections
hold each platform's own encoding of the local APIC and pending events:
a file from Linux/KVM loads only on Linux/KVM, one from Windows/WHP only
on WHP. HD Audio's section `HDA0` is versioned inside (the byte after
"present"): version 1 until 0.6, version 2 (0.7) adds the codec's input
side (the ADC's and the microphone pin's state) after version 1's fields;
a version 1 body still loads, its input side as at power-on. Whether the
microphone is on is not saved. The virtio GPU's section is `VGP0`, or `VGP1` (0.6) when the guest
used 3D (`-gpu3d on`): `VGP0`'s body plus the 3D resources' contents and
each GL context's replay stream (docs/GPU3D_SNAPSHOTS.md). A file with
`VGP1` loads only where 3D can be rendered; an older vslop finds no `VGP0`
and refuses it ("incomplete"). With `-monitors` 2-4 (0.7) `VGP0`/`VGP1`
hold monitor 1 as before and the number of monitors in the device's saved
configuration (`num_scanouts`); an optional section `VGM0` follows with
`u32` layout 1, `u32` the count (equal to `num_scanouts`), for each of
monitors 2..count the size asked of the guest (`u32` width, height) and
its scanout (`u32` resource, x, y, width, height; resource 0 none), then
`u32` the scanout the cursor is on. Layout 2 (written only while a
monitor is disconnected; with every monitor connected the section stays
layout 1) adds one `u32` after it: bit k set = monitor k + 1
disconnected (bit 0 never). Layout 1 loads with every monitor connected.
`VGM0` is written only with more than
one monitor, so a one-monitor file is what it was before 0.7 and an older
vslop loads it; one with `VGM0` an older vslop refuses ("incomplete"). A
file without it loads as one monitor; one with more monitors than
`-monitors` gives is refused.

Section `LNK0` (0.7.0, optional) holds the network cables
(`src/net/net_link.h`): `u8` cards, then per card `u8` 1 = the cable in, 0
= pulled out. It is written only while a cable is out; a file without it
(every older one) loads with every cable in, and an older vslop skips it.
A load refuses another number of cards or a value other than 0 or 1.

Format 6 (0.6.5) is format 5 with the Hyper-V enlightenments' state, written
only by a machine with `-hyperv` on (every other file stays format 5, so
older vslops load it; they refuse format 6 by its number). Section `HYV0`
comes before the CPUs: `u32` the `-hyperv` features the guest had (the
bits of `src/core/cpu_hyperv.h`), `u8` platform, `u8` 1 = a time follows,
`u64` the partition's reference time (Linux/KVM: the kvmclock in ns;
Windows/WHP: 100 ns units). Each `CPU0` body then ends with `u32` count,
that many `u32` MSR + `u64` value pairs (the synthetic MSRs: guest OS id,
hypercall page, reference TSC page, VP runtime, VP assist page, SynIC
control, pages and SINTs, the synthetic timers' config and count - those
the features bring), and three blocks, each `u32` length + bytes (at most
4 KB): the SynIC message page, event flag page and synthetic timer state
as WHP gives them (empty on KVM, which keeps the pages in guest RAM and the
timers in the MSRs). A format 6 file loads only with the same features;
a format 5 file only without `-hyperv`. Every value is checked as the
guest could have written it before anything is loaded.

Format 7 (0.6.5) carries the state of a hypervisor running in the guest
(`-nested` with VMX or SVM switched on), written only when a CPU has it
(every other file stays format 5 or 6). `HYV0` is there exactly when the
machine had `-hyperv` on, and each `CPU0` body has format 6's Hyper-V
part then (only then), followed by the nested part: `u32` count (at most
4), that many `u32` MSR + `u64` value pairs (IA32_FEATURE_CONTROL 3Ah,
VM_CR C0010114h, VM_HSAVE_PA C0010117h: those the processor has), and one
block, `u32` length (at most 16 KB) + bytes: Linux/KVM's `struct
kvm_nested_state` (flags, format VMX 0 / SVM 1, size, a 128-byte header,
then the VMCS or VMCB pages) or Windows/WHP's `WHV_X64_NESTED_STATE`
(8 KB); empty when the CPU's hypervisor holds no state. A CPU with
CR4.VMXE or EFER.SVME on and an empty block is refused. The block's
header, the MSRs' values and sizes are checked before anything is loaded,
the rest by the hypervisor (KVM on each CPU before anything changes). A
format 7 file loads only with `-nested`.

`tpm.state` (`-tpm`) is libtpms' own permanent-state blob, as libtpms
writes it; `efivars.fd` (`-bios-vars`) is the firmware's variable store,
the same bytes as OVMF_VARS.fd. vslop adds no header to either, except
with `tpm-protect = user` (0.6.5, Windows): the TPM state is then encrypted
for the Windows user with DPAPI behind a 20-byte header - the magic
`vslopTPM`, a version (1), flags (bit 0: DPAPI, current user) and the
DPAPI blob's length, each 32-bit little-endian - and DPAPI's entropy
binds it to the VM's `uuid` (src/dev/tpm_file.h). A plain state never
starts with the magic; a vslop older than 0.7 cannot read an encrypted
one (it refuses it as a damaged TPM state).

## Stable since 0.4

From 0.4 on (docs/ROADMAP_1.0.md "Formats frozen"), every later vslop and
vslop-manager:
- **reads every vm.cfg** a vslop-manager from 0.2 on wrote, and every
  file in format 1 or 2, to the same options: a key keeps its name and
  meaning, a value its spelling. Keys and values are added, never
  renamed; a key that loses its option is read and ignored with a note
  (as `sandbox` is), never refused. A file in a format above what it
  knows is refused ("written by a newer vslop"). Exempt: the keys of the
  experimental options (docs/USAGE.md "Which options are stable":
  `hyperv`, `mem-pages`, `x2apic`, `virtio-blk-empty`, `nofast`, `gditext`,
  `accel`, from 0.6.4 `priority`, `cpu-limit`, and from 0.7 `tpm-protect`, `max-cpus`, `mem-max`, `mem-now`), whose values may still change;
- **reads every snapshots.cfg** (format 1) and its images and state
  files, and every `linked-clones.cfg`, as 0.2, 0.3, 0.4 and 0.5 wrote them;
- **loads every machine state file** of format 5 that a vslop from 0.2 on
  saved (and of formats 6 and 7 from 0.7 on) on the same platform, on a machine started with the same options
  (the exceptions 0.2 already had are below). A section's layout never
  changes under its tag: a new layout gets a new tag (`PIC1`), and the old
  tag stays readable;
- **reads every TPM state and UEFI variable store** an older vslop wrote
  (their formats are libtpms' and the firmware's; vslop pins libtpms and
  takes a new release only when it reads the older state:
  tools/third_party.lock).

What may change: new keys and values (a vslop older than the file then
stops at the first one it does not know, with its line number, which is
the intended refusal), new optional sections, new files in the folder
(such as `labels.cfg`, 0.6: data a newer manager keeps that older
programs need not read goes into a file of its own, never a new vm.cfg
or manager.cfg key).

`tests/test_compat.sh` holds vslop to this: it loads what each release from 0.2 to 0.6 wrote (`tests/compat/0.2/` to `tests/compat/0.6/`, written by those
releases with `tests/compat/make_fixtures.sh`): vm.cfg from each preset,
machine snapshots, a disk snapshot tree with differencing VDIs and a live
snapshot, a TPM state, a UEFI variable store. Each release adds its own
fixtures.

## Known quirks (kept for compatibility)

- **vm.cfg**: `disk` and `drive` are the same key; `hda`, `cdrom`, `fda`,
  `hd-bus`, `ahci`, `ide` (format 1's way to name the boot disk) stay
  beside `disk`; `noagent` and `agent = off` are the same; `nic` is a key
  as well as the second `net` line. `#` starts a comment only at the start
  of a line. `name`, `os`, `icon`, `note` and `usb-device` are the
  manager's; vslop itself ignores them.
- **snapshots.cfg, raw bases without a hash** (including format 1):
  a raw base image is recognised by its size and
  modification time. The time is the host's own (Linux: nanoseconds + 1,
  Windows: FILETIME), so a VM folder with snapshots must be copied with
  its files' times (Explorer, robocopy, `cp -p`, tar), and moving one
  between a Linux and a Windows host makes its raw-based snapshots refuse
  to open ("has been written since the snapshot was taken"). VDI-based
  snapshots do not have this.
- **snapshots.cfg** keeps `format = 1` for the keys 0.3, 0.4 and 0.7
  added (`state`, `linked`; `aside`, `aside-top`, `aside-images`): a vslop
  older than the key refuses the file at that key.
- **Machine state files** need the same options at load (RAM, CPUs,
  devices, disk sizes, TPM file), do not hold disk contents (except a
  live snapshot's, through snapshots.cfg), and do not move between KVM
  and WHP. A snapshot saved by vslop 0.2 is refused on a machine with a
  virtio-net card, `-nic` cards or `-drive` extras (0.2 did not save
  them). x2APIC (on by default since 0.6.1) is the one option that may
  differ: a snapshot from before 0.6.1 (CPUs in xAPIC mode) loads with it on
  or off, but one taken with a CPU in x2APIC mode needs it on (refused
  with x2APIC off, naming the setting). The empty CD drive 0.7 adds to a
  machine without one (`-cd-drive on`, the default) may differ too: a
  file taken without it (any vslop before 0.7, or `-cd-drive off`) loads,
  and the machine goes on without the drive until its next start; the
  disc in that drive is not compared (the guest is told of a disc
  change instead). A `-cdrom` drive is compared as before.
- **TPM and UEFI files** have no vslop header, so vslop cannot say which
  vslop wrote them. A UEFI store fits only a firmware build with the
  same store size (OVMF's 2 MB and 4 MB builds differ).

## Compatibility

- **Old files load unchanged.** A file without `format` (or `format = 1`)
  is format 1: `hda`/`cdrom`/`net` read as always. Format 2 only adds keys,
  so vslop and the manager of this version read both.
- **Newer files are refused cleanly** by an older vslop: format 3 gets the
  error "written by a newer vslop", not a half-understood machine. An older
  vslop that predates `format` stops at the first unknown key with its line
  number, which says the same.
- The manager writes `format = 2` when it saves a VM, keeps the comment
  lines at the top of the file, and keeps options it has no control for in
  their place.

## Why not VirtualBox's .vbox

| | `.vbox` | vslop's `vm.cfg` |
|---|---|---|
| Form | XML with namespaces, version attributes, nested elements; edits by hand break it easily | one `key = value` per line: readable, `diff`-able, mergeable, greppable |
| State | the VM file plus `VirtualBox.xml` (the global media registry, extra data), `.vbox-prev`, a lock while running | the folder is all of it: no global registry, nothing outside it |
| Disks | registered by UUID; a moved disk breaks the VM until re-registered | a path, relative to the folder or absolute; move the folder and it still starts |
| Portability | needs "export appliance" (OVF) to move cleanly | copy the folder |
| Behaviour | many settings change defaults by VirtualBox version | each line is a documented command-line option; `vslop -config vm.cfg` shows exactly what runs, and the same line works on a command line |
| Safety | parsed by a full XML parser | a small lexer with size, line, count and UTF-8 limits; fuzzed (`tests/fuzz/fuzz_config.c`) |

Import keeps the VirtualBox VM working: the manager's "Import VirtualBox
VM..." reads the `.vbox` read-only and writes a new vslop folder whose
`disk` lines point at the existing `.vdi` files where they are (or at the
`.vbox` itself when the disk has snapshots, which vslop follows). Never run
the same disk in VirtualBox and vslop at once.

VirtualBox names a VM's images by absolute paths in `VirtualBox.xml` (and
sometimes in the `.vbox`): `G:\VSlopVM\DEV/Snapshots/{uuid}.vdi`. When the
VM's folder has been moved and such a path is missing, vslop looks for the
image's file name in the `.vbox`'s folder and its `Snapshots` folder, takes
it only when the image's UUID in its header is the registry's, and says so
("the VM's folder has moved"). Parents further down the chain are found in
those folders by their UUID, as before.

## Where it is implemented

- `src/disk/disk_snap.c` - snapshots.cfg (read, check, write; the current
  state for `-config`), `src/disk/disk_snap_ops.c` - `vslop -snapshot`,
  `src/disk/vdi_diff.c` - differencing images and the merge;
  `tests/test_disk_snap.sh` (+ `.c`), `tests/test_disk_snap_linux.sh`,
  fuzz target `snaptree`.

- `src/core/vslop_config.c` - the lexer and `-config` loader (both
  programs); `tests/test_config.c` (+ `.sh`) unit tests, also under Wine;
  `tests/fuzz/fuzz_config.c` fuzz target (with the manager's readers).
- `src/manager_core.h` - the manager's reader/writer of the same file
  (`mgr_vm_parse()`, `mgr_vm_write()`) and the `.vbox` importer;
  `tests/test_manager.c`.
- `src/disk/drives.c` (`-drive`), `src/net/net_user.c` (`-nic`) - the
  devices format 2 can list more than one of; `src/net/net_inet.c` - a
  `net` line's `internal=NAME`.
