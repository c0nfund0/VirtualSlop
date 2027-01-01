# Disk formats

Which disk image formats vslop opens, on which engine, and how. The
user-facing side is in docs/USAGE.md ("VHD disks", "VHDX disks",
"VirtualBox disks"); the HCS engine's own use of a disk is in
docs/HCS_ENGINE.md "The disk". This file is for whoever works on the
readers.

| Format | Native engine | HCS engine | Snapshots, linked clones | Reader |
|---|---|---|---|---|
| raw (`.img`, anything without a known header) | read, written | converted once to a VHD | yes (VDI differencing images on top) | `bios/bios_disk.c` |
| VDI (VirtualBox, with its snapshot chains) | read, written | converted once to a VHD | yes | `disk/disk_vdi.c`, `disk/vdi_diff.c` |
| VHD fixed, dynamic | read, written (0.7.0) | as it is | yes (differencing VHDs on top, 0.7.0) | `disk/disk_vhd.c` |
| VHDX fixed, dynamic, 512-byte logical sectors | read, written (0.7.0) | as it is | yes (differencing VHDXs on top, 0.7.0) | `disk/disk_vhdx.c` + `disk/disk_vhdx_host.c` |
| VHDX with 4096-byte logical sectors | refused (the controllers show 512-byte sectors) | as it is | refused | |
| differencing VHD (type 4), differencing VHDX | read, written, with their parents (0.7.0) | as it is | yes | `disk/disk_chain.c` (below) |
| VMDK, VHD, VDI inside an OVA/OVF | imported (converted into a VDI) | - | - | `disk/img_read.c` |

The format is always taken from the file's bytes, never from its name:
`disk_open()` tries the VDI reader, then VHDX (`"vhdxfile"` at 0), then
VHD (the `"conectix"` footer), then takes the file as raw.

## VHDX (0.7.0)

[MS-VHDX] version 1, read and written in place, so one `.vhdx` is the
disk of both engines and a Hyper-V VM's disk opens without converting.

**Layout read** (disk_vhdx.h has the field offsets): the file identifier;
two 4 KB headers, the valid one (signature, CRC-32C) with the higher
sequence number current; two region tables (table 1 if its CRC holds,
else table 2) naming the BAT and metadata regions; the metadata table
(file parameters - block size, has-parent -, virtual size, logical and
physical sector size, page 83 data, parent locator); the BAT, one 64-bit
entry per payload block and one sector-bitmap entry after each
chunk-ratio of them.

**Log.** A header with a non-zero log GUID may have a log to replay. The
reader finds the active sequence (the highest-numbered head whose chain
from its tail is whole and valid), checks every entry of it before
writing anything, then writes it, flushes, grows the file to the head's
LastFileOffset and empties the log. Read-only (a parent in a chain, a
file another program holds), the replay is held in memory over the
file's bytes and the file is not changed. vslop's own writes use the log only for BAT pages: data first
(flushed), then a one-entry log sequence for the BAT page (flushed), the
page in place (flushed), and the entry overwritten (flushed). Between
writes the log holds no valid entry, so a vslop that ended without
closing the disk (the normal case: the process ends) leaves a file every
reader opens read-only.

**Bounds** (everything in the file is untrusted): log at most 32 MB, BAT
at most 2^24 entries, disk at most 64 TB, region and metadata tables at
most 2047 entries, blocks 1 to 256 MB; every region and block inside the
file and clear of the others; replay never writes the first 192 KB or the
log; zero descriptors at most 4 GB per replay; at most 16 heads tried.

**New files:** `vslop -create disk.vhdx MB` and `vslop clone` into a
`.vhdx` name write a dynamic VHDX as Hyper-V makes one: 32 MB blocks,
512-byte logical and 4 KB physical sectors, a 1 MB log.

**Not done:** TRIM gives no space back (a hint, ignored),
`-compact`, 4 KB logical sectors on the native engine (refused: IDE,
AHCI, virtio-blk and NVMe all show 512-byte sectors; adding 4Kn to each
controller is possible but is a device change of its own).

**Tests:** `tests/test_vhdx.sh` (unit test under ASan/UBSan: 36 hostile
files, 12 hand-made logs, a crash at every step of four writes with any
subset of unflushed writes and torn writes; qemu-img both ways; a stopped
write's log; a VHDX floppy booting on KVM), `tests/test_vhdx_linux.sh`
(Alpine on KVM: a `vslop -create` VHDX on virtio-blk and a qemu-img fixed
one on AHCI, the guest writing into a new block, qemu-img checking
after), fuzz `vhdx`.

### What the owner checks on Windows (HCS)

Nothing of VHDX has run on Windows. In one session, on a vslop.exe of
this branch:

1. `vslop -create C:\VMs\t\disk.vhdx 65536`, then a vm.cfg with
   `disk = disk.vhdx`, a Windows 11 ISO, `engine = native`: install
   Windows on the native engine; restart it once.
2. Switch the same VM to `engine = hcs` and start it: Windows boots from
   the same file (Hyper-V's own VHDX driver on a file vslop made and
   wrote). Shut it down cleanly.
3. Back to `engine = native`: it boots again (vslop reads what Hyper-V
   wrote: Hyper-V's log entries, its block allocation).
4. `Get-VHD C:\VMs\t\disk.vhdx` and `Mount-VHD -ReadOnly` (Hyper-V's
   PowerShell) accept the file after each engine; `Optimize-VHD` is not
   needed.
5. A VHDX from Hyper-V Manager (a Generation 2 VM's disk, 512e default):
   `-hda` it on the native engine with `-bios` (UEFI): it boots. A 4Kn
   VHDX (`New-VHD -LogicalSectorSizeBytes 4096`) is refused with the
   message naming the HCS engine.
6. Kill vslop.exe (Task Manager) while the guest writes, start again: no
   replay message is needed, the disk checks (`chkdsk` in the guest).

## Making a disk larger

`vslop -resize` (VM off; `disk/disk_resize.c`) and `disk_grow_live()` (the
image a running machine has open, under the device lock;
`disk/disk_grow.c`, the control port's `disk grow`) use the same steps.
Never smaller. Each arrow is a flush; a stop anywhere leaves the disk
whole, at its old or its new size.

| Format | VM off | Running | Steps |
|---|---|---|---|
| raw | yes | yes, on a drive with sparse files | the file's length |
| VDI dynamic | yes | yes | disk_resize.h |
| VDI fixed | no | no | |
| VHD dynamic | yes, to 2040 GB | the same | the footer behind the room needed -> blocks in the bigger table's way copied -> their entries -> the new entries (no block) -> the header's count -> the footer's copy at 0 -> the footer at the end, which decides |
| VHD fixed | yes, to 2040 GB | no | the footer at the new end -> the old one zeroed |
| VHDX dynamic | yes, to 16 TB | the same | the new BAT entries, or a bigger BAT in a new region at the end -> one log entry with the disk size and both region tables -> the pages in place -> the entry invalid |
| VHDX fixed | yes, to 16 TB | no | the same, the new blocks at the end of the file first |

- Fixed images are refused while the machine runs: they hold all of their
  space in the file, and Windows writes zeros up to a write near a long
  file's new end, with the device lock held. Raw images grow live only as
  sparse files, for the same reason. A fixed VHD's only footer also has to
  move.
- A fixed VHD has no second footer. Where a file system keeps a file's new
  length but not its data over a power failure, the new footer can read as
  zeros: `-resize` to the same size writes it again. A dynamic VHD has the
  copy at 0, which the reader takes when the file's last sector is all
  zeros (only then).
- What builds on the image refuses it: `snapshots.cfg`,
  `linked-clones.cfg` (also when they cannot be read), or a differencing
  image in `Snapshots` (VHD, VHDX: in its own folder too) that names it.
  A child somewhere else is not found.
- A VHD whose creator is Virtual PC, Virtual Server or qemu gets the
  creator `win `: qemu-img takes those files' size from the CHS geometry,
  which cannot say most sizes.

**Tests:** `tests/test_disk_grow.sh` (Linux, no guest; raw, VDI, VHD, VHDX
of qemu-img and of vslop): stopped after every write, change of length and
flush with up to 32 combinations of what was not flushed, each operation
failing, the results compared and checked by qemu-img, a stopped VHDX's
log replayed by qemu-img; `tests/test_disk_snap.sh` (the refusals with
snapshots); fuzz `vhd` and `vhdx` (each image that opens is grown).
Nothing of it has run on Windows, and no grown VHD or VHDX has been opened
by Hyper-V yet.

## Importing a Hyper-V VM (0.7.0: minimal)

A Hyper-V VM's `.vhdx` (512-byte logical sectors, the default for
Generation 2 and 1 disks) opens as it is: make a VM folder whose vm.cfg
names it (`disk = NAME.vhdx`; copy the file in, or `vslop clone` an
existing VM's disk into a `.vhdx`), `-bios` for a Generation 2 VM (UEFI,
Secure Boot keys from the Microsoft template), none for Generation 1. The
`.vmcx` configuration and its `.vmgs` (Generation 2: UEFI variables and
the vTPM) are not read; a VM with BitLocker needs its recovery key on the
native engine. Later (not in 0.7.0): `vslop import DISK.vhdx` making that
folder (GPT seen on the disk -> UEFI), the manager's disk pickers listing
`.vhdx` (manager code, another agent's area), VHDX inside an OVA
(`img_read.c`).

## Differencing VHD and VHDX: chains, snapshots, linked clones (0.7.0)

vslop's disk snapshots and linked clones work on VHD and VHDX disks in
the disk's own format, so the HCS engine (Hyper-V) runs the same files as
they are. `src/disk/disk_chain.c` finds and checks the chain;
`disk_vhd.c` and `disk_vhdx.c` read and write the formats.

**A chain.** A differencing VHD (type 4: its parent's unique id and time
stamp in the dynamic header, parent locators W2ru and W2ku with UTF-16
Windows paths) or a differencing VHDX (has-parent; parent locator item:
`parent_linkage` = the parent's DataWriteGuid, `parent_linkage2`,
`relative_path`, `absolute_win32_path`, `volume_path`) is the writable top
of a chain of read-only parents. Each parent is found and checked before
anything of it is read (SECURITY.md "VHD and VHDX chains"):
- the relative locator, taken relative to the child's folder; else the
  last part of the absolute one, as a name in the child's folder. No
  absolute path, drive, `:` (streams, devices), UNC path, DOS device name,
  wildcard or name ending in a dot or space is followed;
- `..` only as far as the VM folder: the child's folder, or the one above
  it when the child is in `Snapshots`. Outside it, only a disk vm.cfg
  names, exactly (a linked clone's source image);
- no link on the way: the parent's real path must be the folder's real
  path plus the parts;
- the same format and size, opened read-only, and its identity is what
  the child recorded: a VHD's unique id, a VHDX's DataWriteGuid
  (`parent_linkage`, or `parent_linkage2`);
- at most 60 files, no file twice (a loop) by the host's file ids.

**Reads** go down the chain: a VHDX block FULLY_PRESENT reads from the
child, NOT_PRESENT (or UNMAPPED/UNDEFINED) from the parent,
PARTIALLY_PRESENT sector by sector through its sector bitmap (bits taken
LSB first); a VHD block is the child's where it is allocated and its
bitmap bit is set. **Writes** go to the top only, a whole block at a
time: the first write to a block the child does not hold copies the rest
of the block from the parent (a PARTIAL block is filled in place), so the
child never needs a sector bitmap write; then the block becomes FULL
(VHDX: the BAT page through the log; VHD: data flushed, then the BAT
entry). Hyper-V reads such a child as it is.

**vslop's own differencing files.** A VHDX child has 2 MB blocks, 512-byte
logical sectors, the locator 128 KB into its metadata region (room for a
relink) and `relative_path` plus, on Windows, `absolute_win32_path`. A
VHD child has two dynamic header slots, at 512 and 1536, each with its own
two locator areas (2048 bytes each): a relink writes the slot not in use,
flushes, then switches the footer's data offset (one sector at the end,
then the copy at 0), so a crash leaves the old parent or the new one
named, never half of each.

**Snapshots** (disk_snap_ops.c): snapshots.cfg as before; a snapshot of a
VHD disk makes `Snapshots/{UUID}.vhd`, of a VHDX disk `.vhdx` (a raw disk's
stay VDIs). The image's kind is its name's extension; snapshots.cfg's
image line keeps `vdi` for every non-raw image, so the file format is
unchanged and a 0.6 vslop refuses such a tree (its own name check), not
misreads it. The identity listed is a VHD's unique id or a VHDX's page 83
id. Take, restore, delete and repair keep their order (disk_snap_ops.c's
top comment); the VHD/VHDX steps are `vxc_create_diff()`,
`vxc_merge()` and `vxc_relink()`; live take and restore switch the
running disk with `vxc_push()` and `vxc_switch()`.

**Merge (delete), crash-safe:** every block the child C holds is written
into its parent I through I's own crash-safe write (VHDX: data, then BAT
through I's log; VHD: data flushed, then the BAT entry), C shadowing it
until the commit, so the chain reads the same at every step. A VHDX parent
keeps its DataWriteGuid through the merge (`VHDX_KEEP_DATA_GUID`), so C and
its siblings stay valid children of I. Then the commit, C's children
relinked to I, C deleted; repair finishes any of it.
Combine and `detach-disk` (0.7.0) fold more than one layer and are not
done for these formats yet: refused before anything changes.

**Linked clones:** the clone's `Snapshots/{UUID}.vhd` or `.vhdx` builds on
the source snapshot's image. Its relative locator is written from the
clone's temporary folder, which is renamed into place beside the source's
(the same depth), so the relative path stays true.

**HCS.** Hyper-V opens the chain through the same locators. hcs_win.c
gives the VM access to each parent (`hcs_chain_access()`: the paths from
`vxc_chain_paths()`, found and checked as above) and takes it away at the
end and on every failure. A VM whose snapshots are VHDs or VHDXs runs on
HCS; one with VDI snapshots is still refused there.

**Not done:** chains Hyper-V made (checkpoints, `.avhdx`) open when their
locators meet the rules above (a checkpoint in the VM folder), but
vslop's snapshot list does not show them; snapshots of a VHDX with
4096-byte logical sectors are refused; parents on a removable drive are
not reopened after the drive comes back (the top is); qemu-img cannot
open differencing VHD or VHDX files, so only merged bases are compared
with it.

**Tests:** `tests/test_disk_chain.sh` (both formats: a three-file chain
read, written, merged and relinked, the merged base compared by qemu-img;
128 crash points of merges, relinks and new blocks, each leaving a chain
that opens and reads old or new data and finishes when run again; 14
hostile locators, a link, a changed parent, a loop and a 61-file chain
refused); `tests/test_disk_snap.sh` (VHD and VHDX bases: take, restore,
`-keep`, delete with merges, the merged base compared by qemu-img; every
file change of take, restore and delete crashed and repaired; live take
and restore with their crash points; VHD and VHDX linked clones); fuzz
`vhdx` (flag 16: a differencing VHDX, its locator and copy on write) and
`vhd` (differencing VHDs).

### What the owner checks on Windows (differencing disks)

Nothing of this has run on Windows. On a vslop.exe of this branch:

1. A VM on a `.vhdx` (512-byte sectors), powered off: `vslop -snapshot VM
   take one`; start it on the native engine, write a file in the guest,
   shut down; `take two`.
2. Switch it to `engine = hcs` and start: Windows boots from
   `Snapshots\{UUID}.vhdx` with its parents (Hyper-V's own reading of
   vslop's locator: `relative_path` `..\disk.vhdx`, `absolute_win32_path`).
   If HCS refuses, note its message: the parent locator layout or the
   VM's access to the parents (hcs_win.c) is then the cause.
3. `Get-VHD Snapshots\{UUID}.vhdx` shows `ParentPath`; `Mount-VHD
   -ReadOnly` mounts it.
4. Back on the native engine: `restore one`, then `delete two`, then
   `delete one`: the guest's data as expected each time; `Get-VHD` on
   `disk.vhdx` after.
5. The same with a `.vhd` disk (VHD differencing: the parent time stamp in
   seconds since 2000 and vslop's second header slot at 1536; Hyper-V
   reads the footer's data offset).
6. `vslop clone VM link --linked one`: the clone starts on both engines.
