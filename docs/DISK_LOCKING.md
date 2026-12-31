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
- Not disk I/O but in the same place: the NVMe shutdown flush (once, at the
  guest's shutdown) and live snapshots' flushes (machine paused).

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
3. It lets go of the lock for the host I/O itself: `disk_io_rw()`,
   `disk_io_flush()`, `disk_io_zero()`, `disk_io_discard()`. These touch only
   the image: its handles, a VDI's block map and chain. The image formats
   and their crash-safe write order are the same code as before.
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
  RAM after a reset. Deleting the NVMe I/O queue of the command in flight
  drops it the same way.
- **Other users of the image**: `disk_reopen()` leaves a disk alone while a
  worker counts it in `unlocked_io`; INT 13h (the BIOS on `hd`) and any
  other caller under the lock wait in `disk_io_wait()` until no
  `disk_io_*()` call runs on that image (`io_busy`).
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
