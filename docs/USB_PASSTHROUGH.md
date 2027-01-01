# USB devices from the host (USB/IP passthrough)

Design of `-usbdev`, the control port's `usb` commands and the manager's
USB page: how a USB device plugged into the host reaches a guest. Owner's
request and agreed approach, 2026-12-19. The user guide is docs/USAGE.md
"USB devices from the host"; this file is how it works and why.

## Approach: vslop is a USB/IP client

vslop does not talk to host USB devices itself. A USB/IP server owns the
device and exports it over TCP; vslop imports it and presents it to the
guest on its emulated xHCI controller, as a USB device plugged into a
root port.

- **Windows:** [usbipd-win](https://github.com/dorssel/usbipd-win)
  (GPL-3.0, its COPYING.md; its own signed filter driver; `winget install
  --exact --id dorssel.usbipd-win`, the package id in microsoft/winget-pkgs
  `manifests/d/dorssel/usbipd-win`). Once per device, as administrator:
  `usbipd bind --busid 1-4`. From then on any client may import it from
  TCP port 3240 while it is not in use elsewhere. Binding takes the device
  away from Windows only while a client has it attached.
- **Linux:** the kernel's `usbip-host` driver and `usbipd`
  (`modprobe usbip-host; usbipd -D; usbip bind -b 1-4`).

Why: writing a USB host-side driver for Windows (and signing it) is far
outside a small VM; usbipd-win already is that driver, maintained and
signed, and it is what WSL2 uses for the same job. The protocol is small,
documented (Linux `Documentation/usb/usbip_protocol.rst`) and the same on
both hosts. vslop's client is written from that document; no code is
taken from the Linux client (`vhci-hcd`, GPL-2.0-only: not usable in
this GPL-3.0-or-later project) or anywhere else.

Costs: one TCP round trip per transfer (on 127.0.0.1, tens of
microseconds), so bulk throughput is below native (one transfer in flight
per endpoint, up to 8 on bulk IN endpoints; see below); isochronous IN
(webcams; below), no isochronous OUT.

## Modules

| Module | What |
|---|---|
| `src/net/usbip.c` (+ `.h`) | the protocol: encoding requests, checking and decoding replies, the two blocking operations (device list, import) on a fresh connection. Pure functions apart from those two; no device state |
| `src/dev/usb_pass.c` (+ `.h`) | the passthrough device: `-usbdev`, up to `USB_PASS_MAX` (4) imported devices, each a `UsbDev` for the xHCI, with its connection, its two threads, its table of transfers in flight; `usb list/attach/detach`; `stat` lines; the snapshot refusal |
| `src/dev/dev_xhci.c` | asynchronous transfers: a TD for a passthrough device becomes a `UsbXfer` handed to the device and completed later on the vCPU thread; hot-plug of ports; cancelling |
| `src/dev/usb_hid.h` | `UsbDev` gains `submit`/`cancel` (NULL for the tablet and keyboard) and the `UsbXfer` type |
| `src/host/host_posix.c`, `host_win.c` | `host_tcp_connect_wait()`: a blocking TCP connection with a time limit |
| `src/usbipd_win.h` | usbipd-win's command line, one copy for the manager and `vslop start/usb`: `usbipd state`, `usbipd bind` as administrator, winget install, the releases page |
| `src/vmwin_usb_win.h` | the VM window's Devices > USB devices menu (option B, below: no helper process) |

## Protocol use

Big-endian on the wire.

1. `usb list`: connect, `OP_REQ_DEVLIST` (version 0x0111, code 0x8005),
   read `OP_REP_DEVLIST`: count, then per device a 312-byte record (path,
   busid, bus/dev number, speed, VID, PID, bcdDevice, classes,
   configuration count, interface count) and 4 bytes per interface.
   Close.
2. Attach: connect, `OP_REQ_IMPORT` with the busid, read `OP_REP_IMPORT`
   (status, then the 312-byte record). From then on the connection carries
   URBs for that device only; `devid` = busnum << 16 | devnum.
3. Transfers: `USBIP_CMD_SUBMIT` (48-byte header: seqnum, devid,
   direction, endpoint, transfer flags, length, interval, setup packet;
   OUT data follows) and `USBIP_RET_SUBMIT` (status as a negative Linux
   errno, actual length; IN data follows). The reply does not repeat the
   direction (it is 0 in the reply), so the client must know it from its
   own record of the seqnum.
4. Cancelling: `USBIP_CMD_UNLINK` (its own seqnum, the target's seqnum)
   and `USBIP_RET_UNLINK` (status `-ECONNRESET`: the URB was cancelled and
   no RET_SUBMIT comes for it; 0: it had completed, its RET_SUBMIT comes
   or came).

Error numbers are Linux's on every host (usbipd-win sends the same):
`USBIP_EPIPE` (-32, stall), `-ECONNRESET`/`-ENOENT` (cancelled),
`-ESHUTDOWN`/`-ENODEV` (device gone), `-EREMOTEIO` (short packet with
"short not OK"; treated as success with the shorter length), anything
else a transaction error. They are written out as constants in
`usbip.h`, never taken from the host's `errno.h` (Windows' differ).

## Threads

Per attached device, two threads (`host_thread()`), started at attach and
ending at detach or when the connection fails:

- **sender**: waits on an event; takes the oldest queued URB (and queued
  unlinks) from the device's table under the device lock, then sends
  header and OUT data with the lock released. While it sends from a
  transfer's buffer the entry is marked `sending`; nothing frees or
  completes that buffer meanwhile (a reply that arrives early is kept
  until the send is over).
- **receiver**: reads 48-byte reply headers (`host_recv_wait()` with a
  200 ms limit, to notice a detach), looks the seqnum up in the table
  under the lock, checks the reply against the record (see Security), reads
  IN data into its own bounce buffer with the lock released, and copies it
  into the transfer's buffer under the lock (AUD-01; a reply of up to
  16 KB, as a webcam's bulk reads are, in the same locked step that marks
  the transfer done: one lock round per reply). Then it completes the
  transfer into the guest itself (`xhci_async_run()`, below).

The xHCI's side runs under the device lock, as every device's work does:
`xa_collect()` writes IN data into the guest's buffers, posts transfer
events, raises the interrupt, and starts the next TDs. Since 2026-12-29 the
receiver thread runs it as soon as an answer is in (`xhci_async_run()`);
before, it marked the transfer done and kicked vCPU 0 out of the guest
(`xhci_async_done()` -> `kick()`), and the completion waited for that
vCPU's `xhci_poll()` - an exit and a thread switch on every transfer,
longer whenever vCPU 0 was busy. Other completions (a cancel, the sender
finishing a transfer answered early, the threads ending) still go through
`xhci_async_done()` and the poll. Writing guest memory and raising an
MSI from a non-vCPU thread under the lock is what the AHCI worker does
too: the guest's RAM stays mapped while the lock is held (a machine
reset unmaps it under the lock), and `WHvRequestInterrupt` /
`KVM_SIGNAL_MSI` may be called from any thread. Port changes (attach,
detach, a lost connection) are requests to the xHCI (`xhci_plug()`),
carried out in `xhci_poll()` on a vCPU thread.

**Statistics** (control port `stat`, one line per IN endpoint of a host
device that completed TDs, `xhci_async_stat()`): TDs completed; how many
reads were still pending at the device right after each completion
(average) and the most entries at once, with the endpoint's limit (8 for
bulk IN, 24 while reading ahead, else 1); the time from the server's
answer arriving to the guest's transfer event (p50 and p99 as powers of
two in microseconds, and the longest; for a read made ahead, from the
guest's TD taking it); how often no read was left pending after a
completion - the real device had nowhere to put data - with the total and
the longest such stretch until the guest queued a TD; how often the limit
was reached; and the read-ahead line above. The device line splits the
failed transfers: stalled (a control request the device refuses, as UVC
probes of unsupported controls are), cancelled (by the guest's driver or
vslop: a stream stop unlinks its URBs), device gone, other errors. A webcam that still loses
frames with "no TD left in flight" near zero loses them before vslop
(usbipd-win or the host); with many such stretches, the guest's driver
is slow to give TDs back; a large p99 is vslop's own delay.

The last of the two threads to end completes every transfer still in the
table with "device gone", closes the socket and frees the slot.

Budget (docs/CODING.md 2.5): at most 4 devices, 8 threads, 4 sockets; per
device at most `USB_PASS_URBS` (32) URBs in its table; per xHCI at most
`XHCI_ASYNC` (64) TDs in flight, at most `XHCI_PIPE` (8) of them on one
endpoint (`XRA_DEPTH` (24) reads while reading ahead, each at most 64 KB), each at most `XHCI_ASYNC_BYTES` (4 MB), and at most
`XHCI_ASYNC_TOTAL` (64 MB) of transfer buffers in all (a TD that would
pass it waits on the ring until others complete), allocated per TD and
freed at completion.

## xHCI transfer rings to URBs

One TD in flight per endpoint, except bulk IN (below, "Bulk IN
pipelining"). When the guest rings an endpoint's doorbell and nothing is
in flight there, the xHCI gathers the TD at the dequeue pointer (up to `XHCI_ATD_MAX` = 512 TRBs: a 1 MB bulk TD in 4 KB
pages is 256), without moving the dequeue pointer:

- **control (DCI 1)**: Setup TRB -> the setup packet; Data TRBs ->
  the buffer (OUT: copied from the guest now); the URB goes to endpoint 0
  with the setup packet's direction and wLength.
- **bulk and interrupt (other DCIs)**: Normal TRBs -> one URB of their
  total length on endpoint DCI/2, IN for odd DCIs. OUT data is copied from
  the guest when the TD is gathered. Immediate data (IDT) works as for the
  emulated devices.
- **isochronous**: IN streams as described under "Isochronous IN"
  below; OUT TDs complete at once with a transaction error and one log
  line.

On completion (vCPU thread): IN data goes into the Data/Normal TRBs' buffers
in order; the events are the ones the TRBs ask for (IOC, ISP and short
packets, Event Data TRBs), as for the emulated devices; the dequeue pointer
moves past the TD. A stall (-EPIPE) halts the endpoint with a Stall
event, any other error halts it with a USB Transaction Error event; the
guest's driver then resets the endpoint as on real hardware.

**Why one TD per endpoint:** the dequeue pointer must always point at the
oldest TD not finished, Stop Endpoint must be able to put it back, and a
halted endpoint must not run TDs queued behind the failed one. With one TD
in flight all three are simple. Throughput is then bounded by one round
trip per TD; a 120 KB mass-storage read per round trip on 127.0.0.1 is
still tens of MB/s.

**Bulk IN pipelining** (endpoint type Bulk IN): up to `XHCI_PIPE` (8)
TDs in flight. The xHCI gathers the TD after the newest one in flight
(from that one's end, the dequeue pointer unchanged) whenever the guest
rings the doorbell or one completes, and submits it at once, so all the
TDs the guest queued wait at the server together. Why: a webcam that
streams over bulk (UVC bulk, like the owner's two scanner cameras,
2026-12-29) keeps only a small buffer; while no read is pending at the
real device it drops picture data. With one TD in flight every ~4 KB
read waited for a whole round trip (server, TCP, the receiver, a vCPU
exit, the guest's memory, the next send), and camera A of the scanner
lost 28% of its frames idle and 81% with the guest's CPUs busy. Linux's
uvcvideo queues 5 URBs; usbipd-win sends every URB to the device
without waiting for the one before, and answers in order per endpoint
(`AttachedEndpoint.cs`, read 2026-12-29). The three rules above still
hold:
- TDs complete into the guest strictly in ring order: a finished TD
  waits until every older one on its endpoint has finished; the
  dequeue pointer moves past each as it completes.
- An error on the oldest (a stall, a transaction error, the device
  gone) halts the endpoint as before; every later TD in flight is
  cancelled (unlinked) and its result thrown away, even if it had
  data. The guest's driver resets the endpoint and moves the dequeue
  pointer; the TDs still on the ring then run again. Data the device
  had sent for them is lost, which for a stalled endpoint is nothing
  (a halted device endpoint sends nothing until its halt is cleared).
- Stop Endpoint (and the other cancels below) cancels every TD in
  flight on the endpoint; the Stopped event goes to the oldest, and the
  dequeue pointer stays at its first TRB. usbipd-win aborts the pipe
  once all its pending URBs are unlinked, which this does.
A TD after others that cannot start now (no free entry, over the byte
budget, the device's table full, malformed) is not failed out of order:
it stays on the ring and is taken again when it is the oldest. Bulk OUT,
interrupt and control endpoints keep one TD in flight (nothing here
streams through them, and a mass-storage write must not run ahead of a
stalled command). `tests/test_usb_pass.c` `pipeline_test()`: three TDs
at the server at once, completed in order; a stall on the oldest with
the two behind it answered (no events for them, halted, both sent again
after Reset Endpoint and Set TR Dequeue Pointer); Stop Endpoint with
three in flight (one Stopped event, three unlinks).

**Bulk IN read-ahead** (webcams over bulk; 2026-12-29). Pipelining left
the owner's camera A losing 3-5% of its frames: the host's `stat` showed
vslop's own delay small (answer to guest event p50 16 us, p99 0.5-1 ms)
but stretches with no TD in flight at all, up to 209 ms, because the
guest's uvcvideo keeps only 5 TDs queued (~27 KB at the camera's ~5.4 KB
per TD) while the camera reads a frame out in a burst (about 100 KB in
~18 ms, measured in the guest from the xHCI interrupt pattern: an 82 ms
silence every 100 ms). A guest delay of a few milliseconds inside a burst
leaves the device with no read pending and the frame is lost; in the
guest a 1 ms sleep overshoots by 10-20 ms several times in 20 s, idle or
loaded. So, as the isochronous path decouples guest timing from the
device, vslop now reads ahead on such a stream:
- **When:** after a UVC streaming format is committed on the slot (a
  class SET_CUR of `VS_COMMIT_CONTROL` - `21 01 00 02 ..`, 26 bytes or
  more - completes successfully) the next TD that completes on a bulk IN
  endpoint of the slot sets the endpoint's read size L, its length (at
  most 64 KB).
- **What:** up to `XRA_DEPTH` (24) reads of L bytes are kept at the
  device whatever the guest has queued ("phantom" entries at the end of
  the endpoint's list: submitted, no TD yet). Each TD the guest queues
  takes the oldest phantom when its length is L - exactly the read the
  device would have answered for it - and completes as soon as that read
  is answered, in ring order as before. 24 x 5.4 KB is more than one of
  camera A's frames, so a guest delay of a whole burst is covered.
- **Ends:** a TD of another length (its data read ahead is dropped and
  counted, the TD then runs as usual), Stop Endpoint, Set TR Dequeue
  Pointer, Configure Endpoint, a reset, an error on the oldest TD,
  SET_INTERFACE or CLEAR_FEATURE(ENDPOINT_HALT) on the slot. Only the next
  commit starts it again. Phantoms still at the server are unlinked.
- **Why it is safe:** only the guest's own device is affected - a guest
  that commits on another kind of device can at worst mangle that
  device's data, as it could anyway. Memory: 24 x 64 KB per endpoint at
  most, within the 64 MB budget; table slots: 24 + the guest's control and
  interrupt URBs, under `USB_PASS_URBS` (32).
- `stat` shows it per endpoint ("read ahead on, L-byte reads: N TDs took
  one, most M answered and waiting, D dropped"). `tests/test_usb_pass.c`
  `readahead_test()`: after a commit and a first TD, 24 reads wait at the
  fake server with no TD queued; five answered reads go to five TDs at
  once, in order, and five new reads replace them; a 500-byte TD unlinks
  all 24 and runs as usual; read-ahead stays off until the next commit.

**Stop Endpoint, Reset Device, Disable Slot, Configure Endpoint (drop),
port reset, controller reset:** the TD in flight is cancelled: the
dequeue pointer stays at its first TRB (Stop Endpoint posts a Transfer
Event with "Stopped" for it, as the specification asks), an UNLINK goes to
the server, and the result, when it comes, is thrown away. The guest
driver then moves the dequeue pointer itself (Set TR Dequeue Pointer).

## Speeds and ports

The xHCI has USB 2.0 ports 1-4 (tablet on 1, keyboard on 2) and USB 3
ports 5-8. A passthrough device goes to a free port of its kind:

| USB/IP speed | xHCI port speed | Ports |
|---|---|---|
| low (1) | 2 (low) | 3, 4 |
| full (2) | 1 (full) | 3, 4 |
| high (3) | 3 (high) | 3, 4 |
| super (5), super+ (6) | 4 (super) | 5-8 |

So at most two USB 1.1/2.0 devices and four USB 3 devices at once (four in
all); a fifth, or a third USB 2 device, is refused with that reason. Not
more ports: the port count is guest-visible (HCSPARAMS1) and in the
snapshot format. A USB 3 port with a device is enabled at once (link in U0,
as on hardware); a USB 2 port waits for the guest's port reset.

## Hot-plug, reset, errors, disconnect

- **attach** (`-usbdev` at start, `usb attach` later): import; on
  success the device is plugged into its port: Current Connect Status and
  Connect Status Change set, Port Status Change Event. Before the guest has
  started the controller, the port simply shows the device.
- **detach** (`usb detach`, vslop exiting, the server closing the
  connection, a protocol error): the port shows disconnect (CCS 0, CSC,
  PED 0) with a Port Status Change Event; TDs in flight complete with
  USB Transaction Error if the guest still has the endpoint running.
  The device goes back to the host (usbipd-win: back to Windows).
- **port reset** by the guest (and controller reset, which resets every
  port): a hub-class SET_FEATURE(PORT_RESET) control URB goes to the
  server, which resets the real device (the Linux stub driver and
  usbipd-win treat that request as "reset the device"); its result is not
  waited for. The device keeps its address on the host side; the guest's
  Address Device command never reaches the device (the xHCI answers it, as
  for the emulated devices).
- **server errors**: an unknown seqnum in a reply, IN data longer than
  asked for, an unknown command, a short read: the connection is a
  protocol error; the device is detached with the reason in `stat` and
  the log. vslop and the guest go on.

## Snapshots

Refused while any passthrough device is attached (`snap_dev_check()`):
a real device's state (its configuration, a half-read file on a stick, a
security key's session) cannot be saved or restored. Message: "detach the
host USB devices first (usb detach BUSID)". Loading a snapshot is refused
the same way while one is attached.

## Sandbox

- **Linux:** nothing new. Connecting is allowed: the seccomp list has
  `socket(AF_INET)`, `connect`, `poll`, `getsockopt` already (the NAT
  needs them); Landlock (ABI 4+) restricts only binding TCP ports, not
  connecting, because the NAT must connect anywhere. A rule for
  "connect only to port 3240" is not possible while the NAT runs in the
  same process.
- **Windows:** nothing new: the job object and mitigation policies do not
  restrict outgoing connections.
- The server address comes from the owner (command line, vm.cfg, the
  control port), never from the guest.

## Security

The USB/IP server and the device behind it are untrusted input, like the
guest. A malicious USB device (BadUSB, a fuzzing device) or a malicious
process listening on port 3240 can send anything. The parts that read
from them:

- `usbip_parse_*()`: fixed-size records; strings (path, busid) cut at
  their field size, NUL-terminated, anything outside printable ASCII
  replaced before it is shown or logged; device count at most 64,
  interface count at most 32 per device; a reply whose version is not
  0x0111 or whose code is not the one asked for is refused.
- The receiver: a RET_SUBMIT must name a seqnum in the table that was
  sent; its actual length must be at most the URB's length (IN) or 0
  bytes follow (OUT); a negative or larger value is a protocol error
  (disconnect), never a copy. A RET_UNLINK for no known unlink is ignored.
  Every read has a length known before it starts.
- The xHCI copies at most the TD's own length into guest memory, through
  `core/guest_mem.h` like every other DMA, and only while bus mastering is
  on.
- Descriptors from the device are not parsed by vslop at all: they pass
  to the guest, whose USB stack must cope with hostile devices anyway, as
  on real hardware.
- The guest cannot reach the network through this: it only sends URBs to
  the one device the owner attached.

`src/dev/usb_pass.c`, `src/net/usbip.c` and the xHCI changes are
guest-facing (docs/REVIEW_POLICY.md); the fuzz target `usbip` feeds
arbitrary server replies to the receiver and the list parser.

## Isochronous IN (webcams)

Webcams (UVC), and the isochronous IN side of other devices, stream
through the same connection. Run on WHP with usbipd-win and two real UVC
cameras of a two-camera scanner in an Ubuntu 24.04 guest (owner,
2026-12-19: 600 frames each at 1280x1024 MJPEG and 10 fps, none missing).
Isochronous OUT (speakers, the playback side of USB audio) is still
refused: each such TD fails with a transaction error and one log line.

- **Guest timing is decoupled from network timing.** The first doorbell
  on an isochronous IN endpoint of a host device starts a stream
  (`UsbDev.iso_start()`): usb_pass keeps `PASS_ISO_URBS` (8) USB/IP ISO
  URBs in flight at the server, each of up to `PASS_ISO_PKTS` (32)
  packets of the endpoint's Max ESIT Payload (at most 128 KB per URB),
  `URB_ISO_ASAP`, replaced as each one comes back, whatever the guest does
  meanwhile. 8 x 32 microframes = 32 ms of the camera's time are always
  requested ahead.
- Returned packets go into a per-stream queue (`PASS_ISO_QBYTES` 2 MB,
  at most 2048 packets: 256 ms at 8000 packets/s). The xHCI fills each
  Isoch TD from the queue in order (one packet per TD, `iso_take()`); with
  the queue empty the TD waits. Frame IDs and SIA are not looked at; no
  Missed Service or Ring Overrun events are made.
- **Drops are counted, never silent**: a packet that finds the queue full
  ("guest too slow"), a packet the server reports with an error status
  ("server errors"), the packets of a reply whose lengths do not add up
  ("bad replies"), a packet cut to a smaller TD, URBs failed as a whole,
  packets flushed when the guest stops the stream. All in `stat` (one
  line per stream), the first five drops also in the log.
- The stream stops on Stop Endpoint, Configure Endpoint (drop, as
  SET_INTERFACE to alt 0 does), Reset Device, Disable Slot, port and
  controller reset, detach: the queue is emptied, the URBs are unlinked;
  replies still coming are read and thrown away (a generation number).
- Wire format: CMD_SUBMIT with number_of_packets and the descriptor
  array after the header; RET_SUBMIT's IN data packed (each packet's
  actual_length, in order, as the Linux stub and usbipd-win send for
  Linux's vhci), then the descriptors. Checked: actual_length at most
  packets x packet size; number_of_packets the one sent (or 0 with no
  data); each packet at most the packet size, and their sum equal to
  actual_length (else the URB's packets are dropped and counted, the
  connection stays). A larger total or another packet count is a protocol
  error (disconnect). Data and descriptors are read into the receiver's
  own buffer and copied into the queue under the lock only while the URB
  and the stream generation are unchanged (AUD-01, AUD-17).
- Control requests (UVC probe/commit, camera terminal, processing unit,
  extension unit GET/SET, SET_INTERFACE) pass through unchanged as
  control transfers; vslop does not filter class requests or unit IDs.
- Budget: at most 2 streams per device, 8 table slots of the device's 32
  kept for control and bulk, 4 MB of queues per device.

## Manager

**vm.cfg.** A VM names its host USB devices in two ways (docs/VM_FORMAT.md):
`usb-device = VID:PID[,serial=S][,server=127.0.0.1[:PORT]]`, the device
itself, or vslop's own `usbdev = [usbip:HOST[:PORT],busid=]ID`, a fixed bus
ID. A bus ID belongs to a port: the same stick in another socket has
another one, so the manager writes usb-device lines, and at every start it
looks up each one's bus ID (`src/manager_usb.h`):

- Windows (vslop-manager, and `vslop start NAME`): `usbipd state`
  (usbipd-win 2.2.0 or later) prints every USB device Windows knows as
  JSON: bus ID (none when unplugged), description, instance ID
  `USB\VID_xxxx&PID_xxxx\SERIAL` (Windows makes up the last part, with
  `&`, for a device without a serial), whether it is shared
  (`PersistedGuid`) and whether a client has it (`ClientIPAddress`).
  `src/usbipd_win.h` runs it: usbipd.exe from `%ProgramFiles%\usbipd-win`
  or an absolute PATH entry, never the current folder; 10 s, 256 KB.
- Linux (`vslop start NAME`): the USB/IP server's own device list on
  127.0.0.1:PORT (`usbip_devlist()`: what `usbipd` shares, with VID:PID)
  and each device's serial from sysfs.

The entry gets the one plugged-in, shared, free device with its VID:PID
(and serial, compared without case: Windows keeps it in upper case). None,
several (two identical adapters and no serial given), unshared or in use:
the entry is left out with a note (the manager shows it and writes it at
the top of console.log; `vslop start` prints it), and the VM starts
without it, as vslop itself goes on when an import fails. The bus IDs
found go onto the command line as `-usbdev usbip:127.0.0.1:PORT,busid=ID`
after `-config vm.cfg` (`mgr_run_args()`); vm.cfg's usbdev lines vslop
reads itself. `vslop -config vm.cfg` alone ignores usb-device lines, and
a VM installed as a Windows service gets only its usbdev lines (its
command line is fixed at install time, when the bus IDs may differ).

Settings > "USB devices" (`src/manager_usb_win.h`): the VM's list (each
entry with its name and what it is now: bus ID, shared, not plugged in)
and the host's devices from `usbipd state`, read when the page is first
shown and on Refresh, so the other pages never wait for usbipd. "Add to
this VM" writes a usb-device line with the device's VID:PID and serial.
Without usbipd-win the page says so and offers "Install usbipd-win"
(winget in a console of its own, after asking; without winget the
releases page), "Manual install..." (the releases page and the steps) and
"Check again" (reads `usbipd state` again: usbipd.exe is looked for in
`%ProgramFiles%\usbipd-win` first, so a fresh install is found without a
restart). Sharing needs administrator rights once per device: the page
explains it, and "Share (administrator)..." (also offered when an
unshared device is added) runs exactly `usbipd bind --busid ID` through
ShellExecuteEx "runas" after asking - the bus ID was checked by the
parser, so the command holds nothing else; nothing else runs elevated.
While the VM runs, "Attach now" / "Detach now" send `usb attach ID` /
`usb detach ID` on its control pipe (a usb-device entry's bus ID looked
up as at a start); the VM's answer is shown cleaned.

## Sharing, for VirtualBox users

VirtualBox ships its own USB capture driver: any device can be taken
from Windows at a click. vslop has no driver: usbipd-win holds the device
and lends it over USB/IP, and it lends only devices that were **shared**
("bound", `usbipd bind --busid ID`). Sharing changes a system setting
(usbipd-win's registry entry for the device, and its filter driver on the
device), so it needs administrator rights; it is done once per device and
stays until `usbipd unbind`. A shared device still belongs to Windows
until a client attaches it.

Only vslop-manager makes that step one click (its USB page has "Share
(administrator)..."; it is not sandboxed): it runs exactly `usbipd bind
--busid ID` through ShellExecuteEx "runas" (`usbipd_bind_admin()`, one
copy); Windows shows its elevation prompt; the bus ID was checked
(`mgr_usb_busid_ok()`), so the command holds nothing else. The VM window
and `vslop usb` (both possibly in the sandboxed VM process) never run
usbipd's bind - they only print the manual steps (option B, 2026-12-20).

### Policies (usbipd-win 4.2 and later)

Found in usbipd-win's source (`Usbipd/ConnectedClient.cs`
`HandleRequestImportAsync`, `Usbipd/Policy.cs`, `Usbipd/Program.cs`;
read 2026-12-20, release 5.3.0), not by running it: no Windows machine
here.

- `usbipd policy add --effect Allow --operation AutoBind --hardware-id
  VID:PID` (or `--busid ID`; at least one of them) adds a rule;
  `usbipd policy list`, `usbipd policy remove --guid G | --all`. AutoBind
  is the only operation. Adding a rule needs write access to usbipd-win's
  settings (the command returns "access denied" otherwise: an
  administrator terminal).
- An import from **any** USB/IP client - not only `usbipd attach --wsl` -
  of a device an Allow rule matches (and no Deny rule) binds it on the
  spot: the server persists it as shared, as `usbipd bind` would, then
  lends it. The client's address is not looked at ("Firewalling is not
  supported yet").
- Such a device is in the server's device list (OP_REQ_DEVLIST) even
  before it is bound, and from then on stays shared.

So a policy is a way to share a kind of device once, ahead of time,
instead of each device as it is first used: with a rule for 0781:5581
every such stick in any port attaches without an elevation prompt. It
widens what any local USB/IP client may take (the server listens on port
3240 for every client, WSL included), so vslop does not add policies on
the user's machine; the user guide names the command as an option. vslop
reads `usbipd state`, whose `PersistedGuid` is null for a device a policy
would allow but that was never attached. Never run: an attach of a
policy-allowed device from vslop (the window's plain attach works for it,
since the server binds on import; the menu does not know about policies).

## The VM window's USB menu (Windows)

Devices > USB devices (`src/vmwin_usb_win.h`; **option B**, the owner's
choice of 2026-12-20: **no helper process**): vslop.exe runs in the process
sandbox once the guest starts (a job object with one active process and
the "no child processes" mitigation, SECURITY.md "The process sandbox"), so
the window cannot run usbipd.exe, winget or a browser - and never tries.
The menu has fixed items: "Attach a shared device..." and "Detach a
device..." open a list: the devices the server on 127.0.0.1:3240 shares
(`usb_pass_devs()`, its OP_REQ_DEVLIST: a connection, no process) or
those this VM has. Their names come from the registry, read only
(usbipd-win's `Devices` keys, else Windows' `Enum\USB`; neither: what
kind of device it is), cleaned (`mgr_usb_clean()`). The list is filled by
a thread. The chosen bus ID is checked (`mgr_usb_busid_ok()`) and goes to
the machine's own attach/detach (`usb_pass_attach()`/`usb_pass_detach()`
on 127.0.0.1:3240, the same code as the control port's `usb
attach/detach`) on one worker thread; the result is a note in the title and, when it failed, a message box with the reason
cleaned (`mgr_usb_clean()`) plus the share steps if the device was not
shared. "Share a device / install usbipd-win..." shows the manual steps:
vslop-manager's Settings > USB devices (the manager is not sandboxed and
does both), or by hand as administrator (`usbipd bind --busid BUSID`,
`winget install --exact --id dorssel.usbipd-win`, the .msi from the
releases page). Without a USB controller the submenu is one greyed line
saying so. SECURITY.md "Host USB devices in vslop-manager" has the threat
note.

The Linux SDL window has no menus: `vslop usb NAME` and the control port.

## vslop usb (a terminal)

`vslop usb NAME [list | attach DEV | detach DEV]` (src/ctl/vmlib.c,
DEV a bus ID or VID:PID): the list from `usbipd state` (Linux: the
server's device list), attach and detach through the running VM's control
pipe (`usb attach|detach BUSID`). vslop never runs `usbipd bind` itself
(option B): attaching a device that is not shared yet is refused with the
manual share steps (vslop-manager's Settings > USB devices, or
`usbipd bind -b BUSID` as administrator). Without usbipd-win it prints the
winget command and the releases page and exits 1.

## Tests

- `tests/usbip_fake.py`: a USB/IP server in Python (standard library):
  exports a mass-storage device (bulk-only transport, SCSI over a small
  disk image, high speed), the same at SuperSpeed, and a loopback device
  (bulk echo, an interrupt IN endpoint that never answers, for unlinks);
  fault modes for the client tests (oversized length, unknown seqnum,
  disconnect in the middle of a transfer, garbage).
  Two UVC cameras (3-1, 3-2), shaped like a two-camera scanner: MJPEG
  only, 640x480 / 1280x720 / 1280x1024 at 10 fps, auto exposure and
  exposure time, gain, a vendor extension unit, alt settings with 512,
  1024 and 3 x 1024 bytes per microframe; they stream on their own clock
  (a microframe with no URB queued is lost, as on hardware), and every
  frame carries a counter and the camera's settings.
- `tests/test_usb_pass.sh` (+ `.c`): the xHCI driven through its
  registers on the stub machine, real sockets to the fake server:
  enumeration, bulk round trips, stall, unlink by Stop Endpoint, every
  fault mode (the device detaches, nothing crashes), `usb list`, snapshot
  refusal. ASan/UBSan.
- `tests/test_usb_pass_linux.sh`: Alpine's kernel with xhci and
  usb-storage on KVM reads the fake mass-storage disk (high speed and
  SuperSpeed).
- `tests/test_usb_pass.sh` also: hostile isochronous replies (sums that
  do not add up, oversize packets, another packet count, a full queue,
  replies after a stop) and their races with the sender and a restart,
  step by step, under ASan and TSan; a camera's stream through Isoch TDs,
  a guest that stops taking packets (drops counted), Stop Endpoint.
- `tests/test_usb_isoch_linux.sh`: both cameras in a Linux guest with
  uvcvideo, captured at once (`tests/uvc_capture.c`): every frame, in
  order, with the exposure, gain and extension unit control the guest
  set.
- fuzz target `usbip` (`tests/fuzz/fuzz_usbip.c`), an isochronous stream
  included.
- `tests/test_vmwin.sh`: the USB menu under Wine (option B): the fixed
  items, attach/detach through the stubbed usb_plug with a checked bus ID,
  a bad bus ID refused before any work, a failed attach shown cleaned with
  the share steps, the instructions box, the busy and no-USB-controller
  states (`tests/test_vmwin_win.c` answers the bus ID dialog through
  `vmu.ask`).
- `tests/test_vmlib.sh`: `vslop usb` (unit, and vslop.exe under Wine with
  the stand-in usbipd.exe): list, attach/detach, the unshared device
  refused with the manual share steps, `--share` gone.
- `tests/test_manager.sh`: the USB page's Install / Manual install / Check
  again.
