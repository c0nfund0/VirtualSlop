# Changing a VM's memory while it runs

How `memory set` works (`src/dev/dev_virtio_mem.c`, `src/ctl/ctl_memory.c`)
and why it was built this way. Using it: docs/USAGE.md "Changing the memory
while the VM runs"; the command: docs/CONTROL_API.md.

## Why virtio-mem

| | Adds memory | Gives it back | Linux | Windows 11 |
|---|---|---|---|---|
| virtio-mem | yes | yes, in blocks of 2 MB or more | `virtio_mem`, in the kernel since 5.8 | `viomem` from virtio-win |
| virtio-balloon | no: only returns what the VM started with | yes, page by page | yes | `balloon` from virtio-win |
| ACPI memory hot-add | yes, in modules | only when the guest can empty a whole module | yes | adds; removal is not supported in the client editions, as far as we know (not verified) |

virtio-mem alone does both in both guests, with one device and one request
queue, so it is the one implemented. A balloon could be added beside it for
going below `-m`.

Checked:
- virtio-win 0.1.302's ISO has `viomem` for w10, w11, 2k16, 2k19, 2k22 and
  2k25 (amd64). Its catalogs carry Microsoft's "Windows Hardware
  Compatibility Publisher" signature, so Windows takes it without test
  signing. Its source is under a 3-clause BSD licence. It is on our
  guest tools disc, and `install.cmd` installs it.
- viomem's source: it waits without limit for each answer, may ask for up
  to 65535 blocks in one request and wants a power-of-two block size. vslop
  answers every request, a large one in slices.

Not verified: viomem was never run on vslop; how much Windows gives back,
and how fast.

## How it works

- `-m` is what the VM starts with. `-mem-max` adds an empty region of guest
  addresses above it (from the next 1 GB boundary past 4 GB and the memory
  there) and the device at 00:1C.0. Without `-mem-max` there is neither, and
  the guest's hardware is what it was.
- The region has at most 1024 blocks, each 2 MB or more, one KVM slot or WHP
  mapping per block. `memory set` changes the size the device asks for; the
  guest's driver picks the blocks and asks for each to be plugged or
  unplugged.
- The region is in the ACPI SRAT (hot-pluggable memory), which Linux and
  Windows need; it is not in the e820 or UEFI map, as it is not RAM yet.
- A block has host memory only while it is plugged. After an unplug it is
  unmapped from the guest, then given back (`madvise(MADV_DONTNEED)`,
  `VirtualFree(MEM_DECOMMIT)`).

## What a hostile guest can do

- It cannot have more than the size asked for: PLUG is refused above it, and
  that is never above `-mem-max`.
- vslop reaches this memory only under the device lock (`gpa_read()`,
  `gpa_write()` take it themselves; WHP's instruction emulation runs without
  it otherwise, and a block given back under it would crash vslop). A
  block stops being RAM there before it is unmapped, so a device whose ring
  or buffer lies in it finds a bad address, as anywhere outside RAM. Blocks
  the 3D renderer holds pointers into, and those an NVMe or virtio-blk
  worker transfers to or from without the lock, are pinned: their unplug is
  answered BUSY.
- Requests are done in slices of about 1 ms, one at a time, so a large one
  does not hold the lock.
- A machine reset takes all blocks away; the guest gets them again when its
  driver starts.

If the host has no memory when the guest takes a block, the request is
answered BUSY and the size asked for goes back to the one before. `memory
set` refuses a growth the host cannot hold with 256 MB to spare.

## Limits

- The guest decides. Linux gives back only what it can empty: memory brought
  online as movable (`echo online_movable >
  /sys/devices/system/memory/auto_online_blocks`, before `virtio_mem` loads)
  comes back far better than the kernel's default.
- Never below `-m` while it runs.
- Added memory is normal pages, also with `-mem-pages large`, and on Windows
  the host may page it out.
- A snapshot taken with added memory needs the same `-m` and `-mem-max`.

## The HCS engine

Microsoft's schema reference has the request (HcsModifyComputeSystem,
resource path `VirtualMachine/ComputeTopology/Memory/SizeInMB`, the new size
in MB). It does not say what the VM's configuration needs for it. vslop
builds the document (`hcs_doc_memory()`) but does not send it: docs/HCS_ENGINE.md
"Memory of a running VM" says how to try it.
