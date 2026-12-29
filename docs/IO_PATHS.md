# I/O paths: how each device hears the guest and answers it

An audit of every device with host I/O behind it (2026-12-29, branch
`perf/io-completion`), made after the USB webcam fix (`fix/usb-webcam`,
docs/USB_PASSTHROUGH.md "Threads"). That fix taught three things:

1. **One request in flight per queue** makes every block wait a round
   trip to the host.
2. **Completions that wait for CPU 0** - the I/O thread marks the work
   done, `kick()`s CPU 0 out of the guest (`WHvCancelRunVirtualProcessor`
   on Windows, `SIGALRM` out of `KVM_RUN` on Linux), and CPU 0's
   `machine_poll()` finishes it - cost an exit and a thread switch each
   time, more while CPU 0 is busy. Completing in the I/O thread itself,
   under the device lock, removes that: guest RAM stays mapped while the
   lock is held (a machine reset unmaps it under the lock), and an MSI can
   be raised from any thread (`WHvRequestInterrupt`, `KVM_SIGNAL_MSI`;
   the I/O APIC delivers its pins as MSIs too). Not through the PIC: an
   interrupt there is delivered by CPU 0's `inject()`.
3. **Per-queue counters** found the cause; guessing did not.

A device's own thread may do guest-visible work only while the machine
runs: `ctl_machine_running()` (src/ctl/control.h) is 0 while paused,
stopped by the debugger, holding a disk write, writing or reading a
snapshot (its RAM is read in place after the lock is let go), or
crashed. Then the work is left for CPU 0, as before.

## Guest notifications: exits, doorbell events

A guest's write to a queue's notify or doorbell register normally exits to
vslop and runs the device on that vCPU's thread. A **doorbell**
(src/core/doorbell.h: KVM ioeventfd, WHP `WHvRegisterPartitionDoorbellEvent`)
lets the hypervisor take the write without an exit and signal vslop's
doorbell thread, which runs the device under the lock. A doorbell event
carries **no value**: it fits virtio (the notify says only "look at the
ring"), and NVMe only with shadow doorbells (the value is in guest RAM).
Policy: on under KVM; under WHP only with `VSLOP_DEBUG=doorbells` (its
doorbell thread woke too slowly there, 2026-12-27); `VSLOP_DEBUG=dboff`
turns them off everywhere.

## The table

"Completion" is where the answer reaches the guest (used ring / CQ entry
/ status written, interrupt raised). "kick + poll" is lesson 2's slow way.

| Device | Guest notification | Work runs on | Completion delivered | In flight | Interrupt |
|---|---|---|---|---|---|
| **NVMe** (`-hd-bus nvme`) | SQ tail / CQ head doorbell registers. **Now**: with shadow doorbells (Doorbell Buffer Config, Linux uses it) the CQ head no longer rings while there is room, and the I/O queues' registers are doorbell events (KVM; WHP with `VSLOP_DEBUG=doorbells`). Without them (stornvme, OVMF): every doorbell exits | the vCPU that rang (or the doorbell thread) | synchronously, in the same call: commands run against the image during the doorbell | everything the guest queued, up to `NVME_KICK_CMDS`/`NVME_KICK_BYTES` per doorbell, rest from `nvme_poll()` (kick) | MSI-X per CQ, or INTx |
| **virtio-blk** (`-hd-bus virtio`) | queue notify: doorbell event on KVM, exit on WHP (unless `doorbells`) | vCPU or doorbell thread | synchronously | all available requests, `VBLK_KICK_BYTES` per notify, rest from `vblk_poll()` (kick) | MSI-X |
| **AHCI** | PxCI register: exit | small commands inline on the vCPU; past `AHCI_INLINE` bytes the AHCI worker thread | inline: synchronously; worker: **from the worker thread** (already the good way) | the port's commands in PxCI (32, NCQ) one after another | MSI or INTx |
| **IDE** | port I/O: exit | vCPU | synchronously | 1 (the protocol) | PIC / I/O APIC |
| **virtio-net**, NAT (`-net user`) | TX notify: exit (doorbell on KVM with `fix/net-doorbell`); RX: no notify (the NAT refills from its poll) | TX: vCPU / doorbell thread; RX: see "Completion" | TX: synchronously (`net_backend_flush()` per batch). **RX: was kick + poll** (the socket-watching thread kicked CPU 0, whose `net_poll()` read the sockets and filled the ring). **Now** the watching thread makes that pass itself under the lock (KVM and WHP) | ring of 256 each way; TX `VNET_TX_PASSES`/`VNET_TX_WORK_MAX` per notify, rest from the poll | MSI-X |
| e1000e, NAT | register writes: exits (about 7 per packet) | vCPU | TX synchronously; RX as virtio-net (now from the watching thread) | descriptor rings | MSI or INTx |
| NAT sender thread (host sends) | - | sender thread (lock let go during `send()`) | a window update for the guest: **kick + poll** (`net_wake_fn`) | one job at a time | - |
| Bridged card (`bridge,ifname=`), internal network (`internal=`) | as the card | vCPU | **RX: polled**: the platform's timer kicks CPU 0 every 1 ms while the adapter or a peer is open (`net_active()`) and `net_poll()` reads it | `BRIDGE_RX_BUDGET` frames per poll | as the card |
| **virtio-fs** (`-share`) | queue notify: exit | vCPU (file system calls under the lock) | synchronously | all available, `VFS_KICK_BYTES` per notify, rest from `vfs_poll()` (kick) | MSI-X |
| **virtio-gpu** 2D | queue notify: exit | vCPU | synchronously | all available, `VGPU_KICK_BYTES`, rest from the poll | MSI-X |
| virtio-gpu 3D (`-gpu3d on`) | queue notify: exit | submit on the vCPU, rendering on the GL thread | fenced answers held until the GL thread is done, then **kick + poll** (`gpu3d_notify`: `kick_try()` / `SIGALRM`, then `vgpu_poll()`); the GL thread must not take the lock (a vCPU may wait on it with the lock held) | up to a queue of held answers | MSI-X |
| **virtio-input** | queue notify: exit (buffers added) | host input on any thread, queued under the lock | **kick + poll** (`vin_poll()`), or at once when the guest adds buffers | `VIN_PENDING` events | MSI-X |
| **virtio-serial** (agent port) | queue notify: exit | vCPU | TX synchronously; RX from the backend's `poll()` in `vser_poll()` (CPU 0's poll, its timer) | one queue's worth per notify | MSI-X |
| virtio-rng | queue notify: exit | vCPU | synchronously; past the rate, from `vrng_poll()` (kick) | `VRNG_KICK_BYTES` | MSI-X |
| **xHCI**, tablet/keyboard | doorbell register: exit | vCPU | transfers complete at once; an interrupt endpoint waiting for input: **kick + poll** (`xhci_input()` -> `xhci_poll()`) | 1 TD per endpoint | MSI or INTx |
| xHCI + USB/IP host devices (`-usbdev`) | doorbell: exit | sender/receiver threads | **from the receiver thread** since `fix/usb-webcam`; cancels and early answers still kick + poll | bulk IN up to 8 TDs (webcam branch), bulk OUT and interrupt 1 | MSI or INTx |
| **HD Audio** (`-audio`) | CORB/stream registers: exits | CPU 0's poll (`hda_poll()`, its timer) | DMA position by time; the sink's thread takes the ring without the lock | - | INTx / MSI |

HD Audio is left to `fix/audio-dropouts`.

## What changed on this branch

- **NVMe shadow doorbells** (dev_nvme.h "Shadow doorbells"): the owner's
  Ubuntu guest on WHP exited 429k times between two `stat`s at
  `C101900C` = BAR `C1018000` + 100Ch, I/O queue 1's **CQ head**
  doorbell: one exit per completion batch. With Doorbell Buffer Config the
  guest writes heads and tails into a shadow page and rings only past the
  controller's EventIdx; with MSI-X the controller sets a CQ's EventIdx to
  its tail, so the head never rings while there is room. Works on WHP and
  KVM, with or without doorbell events. Linux only (stornvme does not use
  it).
- **NVMe doorbell events**: with shadow doorbells on, the I/O queues' SQ
  tail and CQ head registers are doorbell slots, so the rings that remain
  do not exit either (KVM; WHP with `VSLOP_DEBUG=doorbells`). On KVM, an
  Alpine guest's 273 commands took 0 doorbell exits (251 doorbell
  events), against an exit for every one before.
- **NAT receive from the watching thread** (src/vslop_kvm.c,
  src/vslop.c `net_pass_here()`): the pass that socket news earned is
  made on the watching thread under the lock, instead of kicking CPU 0
  for it. Falls back to the kick while the machine is held, without the
  APIC (PIC delivery is CPU 0's), or with `VSLOP_DEBUG=netkick` (to
  compare). On KVM CPU 0's timer is armed again for what the NAT wants
  next (`wake_arm()`); on Windows the timer thread looks at
  `net_next_at()` every millisecond anyway.

## Left as it is, and why

- **virtio-gpu 3D fences**: the GL thread cannot take the device lock
  (deadlock with a vCPU waiting on it under the lock). A helper that
  tries the lock (as `kick_try()` does) and completes when it gets it
  would remove the kick in the common case; not done here.
- **NAT sender's window updates** (`nu_job_done()` -> `net_wake_fn`):
  the sender thread could finish `nu_tcp_attn()` itself under the lock
  as the watcher now does; uploads would gain. Next candidate.
- **Bridged and internal networks**: polled every millisecond by kicking
  CPU 0 (up to 1 ms latency per frame, and 1000 cancels a second on WHP).
  Watching the TAP handle / the peers' sockets from a thread, as the
  NAT's are, would fix both; it needs a waitable handle per platform.
- **virtio-input, xHCI HID**: input events are rare; the kick costs
  microseconds against human time.
- **virtio-fs, virtio-gpu 2D, virtio-serial, virtio-rng doorbells**:
  their work can be long (file system calls) or rare; on the one shared
  doorbell thread a long request would hold up every other device's.
- **In flight = 1**: only USB/IP bulk OUT and interrupt endpoints
  (`fix/usb-webcam` owns that code). The disks take everything the guest
  queued per doorbell.
- **WHP's slow doorbell wake** (152.5 us against 9.4 us through the exit
  for a 4 KB virtio-blk read at queue depth 1, 2026-12-27) is not
  understood: the doorbell thread spins 50 us after each round. Worth a
  WHP experiment: whether the time is the event's wake or the MSI
  (`WHvRequestInterrupt` from a non-vCPU thread to a halted vCPU).

## What to look at in `stat`

- `nvme: N commands in P passes (...), C completions, I interrupts;
  doorbell writes that exited: I/O SQ tail A, I/O CQ head B, admin D; as
  doorbell events E; shadow doorbells on|off; pass (doorbell to
  interrupt) p50 .., p99 ..`. A Linux guest should show `shadow doorbells
  on` and **B near 0** (a few per queue wrap at most). On WHP without
  `VSLOP_DEBUG=doorbells`, A counts every SQ ring and E stays 0; with it,
  A should fall and E rise. Windows guests show `off` (stornvme) and the
  old counts.
- `doorbells: ...; X of Y armed`: with NVMe and shadow doorbells on, 8
  more slots (the 4 I/O queues' SQ tail and CQ head) are placed.
- `exits since the last stat: ... mmio M (ADDR)`: the hottest address
  should no longer be NVMe's BAR + 100Ch.
- `net: socket news since start: H passes made on the watching thread, K
  left to CPU 0 (kicked)`: K should stay small (pauses, snapshots); with
  `VSLOP_DEBUG=netkick` everything goes to K, to compare.
