# Disk I/O and the device lock

Why the mouse and keyboard stuttered while a guest wrote to its disk, what
changed in 0.7, and how to measure it. Code: `src/dev/dev_virtio_blk.c`,
`src/dev/dev_nvme.c`, `src/dev/dev_ahci.c`, the disk layer's
`disk_io_*()` in `src/bios/bios_disk.c`.

## The lock

vslop has one device lock (`LOCK()`, `src/plat.h`): a recursive mutex that
guards all device state. Who takes it:

| Thread | When |
|---|---|
| vCPU threads (CPU 1..N) | every exit that reaches a device: port I/O, MMIO (a virtio notify, an NVMe doorbell, an AHCI PxCI write), EOI |
| CPU 0 (WHP and KVM) | holds it whenever it is not inside the hypervisor's run call: its own exits, `machine_poll()`, interrupt injection, the control point |
| the window / input path | `kbd_raw()`, `kbd_push()`, the virtio-input and USB tablet events; `kick()` takes it too on Windows (`WHvCancelRunVirtualProcessor` under the lock) |
| the display | the window's title and state, the virtio-gpu flush and the SDL frame copy |
| the timer thread (WHP) | `kick()` |
| the doorbell thread | each queue notify that came as an ioeventfd (KVM) |
| the control port | most commands (`key`, `mouse`, `stat`, snapshots) |
| device threads | the AHCI worker, the NAT's sender, the disk workers below |

So any code that holds the lock while it waits for the host disk makes all
of these wait: the other vCPUs at their next exit, the timer and the input
path. On Windows, CPU 0 itself waits at its next exit; a guest whose timer
interrupt is late stutters.

## Before 0.7: who held it during host I/O

- **virtio-blk**: the whole request ran inside the notify, under the lock:
  `vblk_run()` popped every request and called `disk_write_hold()` /
  `disk_read_hold()` / `disk_flush()` / `host_punch()` (and through them a
  VDI's block allocation: a whole block written, the header and block map
  updated). Up to `VBLK_KICK_BYTES` (32 MB) of data per notify, the rest
  from `machine_poll()` (CPU 0, still under the lock). The notify came on a
  vCPU (an MMIO exit; on WHP always, doorbells are off there) or on the
  doorbell thread (KVM).
- **NVMe**: the same inside the SQ doorbell write (`nv_run()`): reads,
  writes, Flush, FUA writes (a host flush each), Write Zeroes and
  deallocate, up to `NVME_KICK_BYTES` (32 MB) or 1024 commands per
  doorbell.
- **AHCI** (since 0.6.5): commands up to 4 MB run inline under the lock;
  larger ones on the AHCI worker, which holds the lock for each 4 MB chunk
  and lets go between chunks; FLUSH CACHE and FUA run on the worker with
  the lock let go. Still under the lock: each chunk's host read or write
  (up to 4 MB) and the inline commands.
- In the same place: the NVMe shutdown flush (once, at the guest's
  shutdown; on the worker since 0.7) and live snapshots' flushes (machine paused).

Measured on KVM before the change (the probe below, 15 s of 1 MB writes in
a Linux guest, -smp 2, a machine shared with other work): a vCPU waited up
to **1.27 s** for the lock after an exit (virtio-blk, O_DIRECT writes;
1.35 s with page-cache writes, 0.87 s on NVMe), a control-port `key` event
took up to **1.29 s** (median 0.06 ms), and the guest's 1 ms sleeps on the
other CPU woke up to 1.07 s late. Each long wait is one host write or
flush that a busy host disk took that long to finish.

## 0.7: the disk workers

virtio-blk (each device) and the NVMe controller have a worker thread, as
AHCI has:

1. A notify (virtio) or SQ / CQ doorbell write (NVMe) only wakes the worker
   (an atomic flag and an event); the vCPU goes straight back to the guest.
2. The worker takes the lock, takes the next request or command, checks it
   (header, ranges, PRPs: guest input is still read once and checked under
   the lock), resolves its guest buffers to host pointers and asks
   `disk_io_may()` (the hold and `-disk-reserve` checks).
3. It lets go of the lock for the host I/O itself (`disk_io_out()`, which
   marks the disk in use before the lock is free): `disk_io_rw()`,
   `disk_io_flush()`, `disk_io_zero()`, `disk_io_discard()`. These touch only
   the image: its handles, the block map, log and chain of a VDI, VHD or
   VHDX. No two open disks share any of that, so the workers of two disks
   run side by side. The image formats and their crash-safe write order are
   the same code as before (a VHDX's new block: about four host flushes,
   which nothing waits for now but the guest's own request).
4. It takes the lock back and answers as before: the status byte, the used
   ring and the queue's interrupt (virtio), the completion entry and the
   MSI-X / INTx interrupt (NVMe), at least every 8 answers and when the
   queue is empty. `disk_io_done()` does the counters and a failure's hold
   (`-werror stop`) exactly as `disk_write_hold()` did.
5. Between passes the worker looks for news for `doorbell_spin_ns()`
   (50 us) before it sleeps, so a guest at queue depth 1 does not pay a
   thread wake-up per request.

Guarantees kept:

- **Order and flushes**: one request at a time, in queue order (NVMe: the
  admin queue, then each I/O queue in turn). A FLUSH / Flush runs only
  after every write answered before it has been written to the image, and
  is answered only after the host flush returned.
- **Holds** (`disk_guard.h`): a refused write is held as before; the retry
  runs it under the lock on CPU 0 (the machine is paused anyway), then
  wakes the worker.
- **Resets**: a device or controller reset (the guest's, or the machine's)
  while the worker has let go bumps a generation counter: the request is
  dropped when the worker takes the lock back, never answered into the new
  queues. The reset waits for the transfer into guest memory that is under
  way (`dma`, at most one range's host call), so nothing writes the guest's
  RAM after a reset; it does not wait for a flush, zeros or a discard,
  which use no guest memory. Deleting the NVMe I/O queue of the command in flight
  drops it the same way.
- **Other users of the image**: `disk_reopen()` leaves a disk alone while a
  worker counts it in `unlocked_io`; INT 13h (the BIOS on `hd`) and any
  other caller under the lock wait in `disk_io_wait()` until no
  `disk_io_*()` call runs on that image (`io_busy`, from `disk_io_out()`
  to `disk_io_back()`). Once `io_busy` is 0 and the caller holds the lock,
  no such call can start before it lets go.
- **Growing** (`disk grow`): `disk_grow_live()` waits in `disk_io_wait()`,
  the lock held, for the host call under way; it does not refuse a busy
  disk. The worker's next request is checked against the new size. AHCI's
  flush counts in `io_busy` too.
- **Memory that goes away** (`-mem-max`): the ranges of a transfer without
  the lock are pinned (`gpa_pin()`), so their unplug is answered BUSY. The
  worker unpins them when it has the lock back, or the reset that waited for
  the transfer does; never both.
- **The end**: before vslop exits (`machine_save_state()`) a host write or
  flush under way runs to its end, at most 5 s.
- **NVMe's shutdown notification** (CC.SHN): CSTS.SHST says "occurring"
  until the worker has run the commands before it and flushed.
- **Interrupts**: what was answered before a flush is signalled before it.
- **Snapshots**: `snap_dev_quiesce()` waits (at most 5 s) for the workers
  to be idle before a save or load (the vCPUs are parked, so nothing new
  arrives); a save writes the RAM after letting go of the lock, so nothing
  may change it meanwhile. `snap_dev_check()` still refuses while a
  request is held or a worker is busy.
- Requests whose guest buffers are not whole sectors (the bounce buffer)
  run under the lock, as before; Linux and Windows send whole sectors.

`VSLOP_DEBUG=diskinline` starts no workers: every request runs inside the
notify under the lock, as before 0.7 (to compare, or as a way back).
Without `host_thread()` (the tests' stub platforms) it is the same.

AHCI is unchanged: its chunks still do their host I/O under the lock (4 MB
at a time). Moving that I/O out of the lock the same way is the next step.

## Measured

KVM (nested, 2 vCPUs, 256 MB), a Linux guest that writes 64 KB with fsync
in a loop on a raw image, every host flush made to take 300 ms, while a
control-port client sends `key` about every 15 ms for 10 s (2026-12-31):

| `key` round trip | median | p95 | max |
|---|---|---|---|
| NVMe, before | 288 ms | 290 ms | 589 ms |
| NVMe, workers | 0.1 ms | 0.2 ms | 2.8 ms |
| virtio-blk, before | 288 ms | 290 ms | 292 ms |
| virtio-blk, workers | 0.1 ms | 0.2 ms | 10.6 ms |

The guest did as many syncs before as after (46): one flush at a time is
all the host gave. Never measured on Windows.

## Measuring

- `VSLOP_DEBUG=exits`: every 5 s the exits by kind; the `lock wait` line is
  the time a vCPU waited for the lock after an exit, average and **max**
  in microseconds.
- The probe used above (not in the repository): a Linux guest (Alpine's
  kernel, `-kernel`/`-initrd`, -smp 2) writes its disk with 1 MB writes for
  15 s (O_DIRECT, or the page cache; a sync every 64 MB) on CPU 0; a
  program on CPU 1 sleeps 1 ms again and again and records how late it
  wakes; on the host a client sends `key shift` on the control port every
  5 ms and times the reply; `VSLOP_DEBUG=exits` gives the lock wait.
- vslbench64's disk rows (bench/b64/HOWTO.txt "Disk tests") for
  throughput and queue-depth-1 latency. Before the change, KVM,
  virtio-blk, a 256 MB raw test disk: 4 KB read 15.8 us (63k IOPS), 4 KB
  write + flush 2.8 ms, sequential read 5.9 GB/s, write 1.5 GB/s.

Numbers on a machine shared with other work are noisy; compare runs made
one after another, several times each.
