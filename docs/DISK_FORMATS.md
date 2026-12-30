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
| VHD fixed, dynamic | read, written (0.7.0) | as it is | refused (Phase 2 below) | `disk/disk_vhd.c` |
| VHDX fixed, dynamic, 512-byte logical sectors | read, written (0.7.0) | as it is | refused (Phase 2 below) | `disk/disk_vhdx.c` + `disk/disk_vhdx_host.c` |
| VHDX with 4096-byte logical sectors | refused (the controllers show 512-byte sectors) | as it is | - | |
| differencing VHD (type 4), differencing VHDX | refused | as it is | - | Phase 2 below |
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
LastFileOffset and empties the log. Read-only, such a file is refused with
a message. vslop's own writes use the log only for BAT pages: data first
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

**Not done:** TRIM gives no space back (a hint, ignored), `-resize`,
`-compact`, snapshots and linked clones of a VHDX (refused), differencing
VHDX (refused), 4 KB logical sectors on the native engine (refused: IDE,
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

## Phase 2 design: differencing VHD and VHDX, snapshots, linked clones

Waits for the owner's go. Goal: vslop's disk snapshots and linked clones
on VHD/VHDX disks, the files usable by the HCS engine as they are
(Hyper-V opens a differencing VHD/VHDX and its chain itself).

**Reading a chain.** A differencing VHD (type 4: parent UUID and time
stamp in the dynamic header, parent locators with Windows paths) and a
differencing VHDX (has-parent; parent locator item: `parent_linkage` =
the parent's DataWriteGuid, `relative_path`, `absolute_win32_path`,
`volume_path`; sector bitmap blocks; PARTIALLY_PRESENT blocks) become a
chain of read-only parents under the one writable top, as disk_vdi.c does
for VDI:
- the parent's path comes from a locator: untrusted. It is resolved once,
  relative to the child's folder, and must stay inside the VM's folder
  (`dsnap_path_inside()`) or a folder the owner names (an allow-list:
  vm.cfg `disk-parents = DIR`, or the path a disk line names); absolute
  locators are tried only as names under those folders; no link or
  reparse point is followed (`host_open` without following, the folder
  walk of host_fs);
- the parent is opened read-only and must be what the child was made
  from: a VHD parent's unique id and time stamp equal the child's
  recorded ones; a VHDX parent's DataWriteGuid equals `parent_linkage`
  (also `parent_linkage2` when present);
- depth at most `DSNAP_MAX_DEPTH`, a loop (the same file id twice) refused;
- reads: a VHDX payload block FULLY_PRESENT reads from the child,
  NOT_PRESENT from the parent, PARTIALLY_PRESENT sector by sector through
  the sector bitmap (bounded: one bitmap block of 1 MB per chunk, cached
  per block); a VHD block's bitmap the same way.
- writes go to the top only: a first write to a block copies nothing (the
  bitmap marks the sectors written; VHD and VHDX both allow a partial
  block), so a write is data, then bitmap, then BAT, each step through
  the log for VHDX and in the footer-first order for VHD.

**Snapshots.** The snapshot tree stays snapshots.cfg (disk_snap.h); an
image entry gains a kind (vdi, vhd, vhdx). Taking a snapshot of a VHDX
disk makes `Snapshots/{UUID}.vhdx` (a new differencing VHDX: its
`parent_linkage` the parent's DataWriteGuid, `relative_path` a bare name
inside the VM folder) and freezes the old top read-only, as for VDI; a VHD
disk gets `.vhd` children. Live take (`vdi_push()`'s twin) switches the
running Disk to the new top under the paused machine. Restore makes a new
child of the snapshot's image. Linked clones: the clone's disks are
differencing images on the source snapshot's images, named by absolute
path in the clone's vm.cfg and recorded in DSNAP_LINKS, as today.

**Merge (delete snapshot), crash-safe:** child C into parent I, the order
of vdi_merge(): each block C holds is written into I first (VHDX: data,
then I's BAT page through I's log; VHD: footer-first), flushed; C still
reads the same at every step because C's blocks shadow I's; then the
commit in snapshots.cfg; then C's children relinked (their parent locator
rewritten through the log; `parent_linkage` set to I's new DataWriteGuid,
which a merge changes); then C deleted. A crash at any point: the next
operation's repair finishes it (merging again gives the same result).

**HCS.** Hyper-V opens the chain itself through its parent locators, so
they must hold paths Windows resolves: `relative_path` (from the child's
folder) and `absolute_win32_path`. Every file of the chain needs the VM's
access entry, not only the top: hcs_win.c's grant then covers each parent
(read) and the top (read/write) and removes them all at the end. A chain
the HCS engine wrote (Hyper-V checkpoints, `.avhdx`) reads the same way
on the native engine.

**Tests planned:** chains made by qemu-img (`-b`, both formats) read and
written by vslop and checked back; hostile locators (`..`, absolute paths
outside, a link, a loop, a wrong linkage GUID, a parent changed since)
refused; snapshot take/restore/delete with crash points (the
test_disk_snap.sh pattern); a linked clone on KVM; the owner's Windows
pass: a checkpoint chain made by Hyper-V booted on the native engine and
the reverse.

**Size:** about the size of disk_vdi.c's chain code plus vdi_diff.c
(roughly 1500 lines with tests), half of it shared between the two
formats. Realistic for 0.7.0 only if it is that release's main disk item.
