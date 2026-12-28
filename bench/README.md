# vslbench - benchmark boot image

Two benchmarks live here: **vslbench** (below), a real-mode floppy image
that ships in the release zips, and **vslbench64** (section
[vslbench64](#vslbench64---the-64-bit-benchmark-os) at the end), a 64-bit
benchmark OS with a host-side counterpart, built with `make bench64`.

`build/vslbench.img` (made by `make`) is a bootable 1.44 MB floppy image that runs eight short tests
and prints a table. It uses only standard PC BIOS services, so the same image
runs under vslop, VirtualBox, QEMU or real hardware. Purpose: put numbers on
vslop versus VirtualBox when the Windows hypervisor is enabled (VirtualBox's
slow "turtle" mode).

## Running it

vslop (Windows):

    vslop -fda vslbench.img

VirtualBox: create a VM (type "Other", "DOS" is fine; 32 MB RAM), add a
floppy controller under Storage, attach `vslbench.img` to it, put Floppy first
in the boot order, start it. The run takes about 35 seconds. The green turtle
icon in the VM window's status bar confirms VirtualBox is running on top of
the Windows hypervisor.

Results stay on screen. They are also written to COM1 if one exists: in
VirtualBox enable Serial Port 1 as "Raw File"; vslop prints COM1 on stderr,
so `vslop -fda vslbench.img 2> result.txt` captures the table.

## What each test means

| test   | what it does                           | what it tells you |
|--------|----------------------------------------|-------------------|
| cpu    | integer arithmetic loop                | raw guest speed; no involvement from the VM program |
| memory | 32 KB block copies                     | same, for memory |
| cpuid  | CPUID instruction                      | cost of an exit the hypervisor answers itself |
| port   | OUT to port 80h                        | cost of an exit the VM program must answer |
| bios   | INT 16h "key waiting?"                 | cost of a BIOS call (DOS makes these constantly while idle) |
| text   | INT 10h teletype with scrolling        | BIOS text output |
| video  | writes to text memory at B800:0        | direct screen access |
| disk   | INT 13h reads of whole floppy tracks   | BIOS disk path, floppy only |

The set runs twice: once with the machine as the BIOS handed it over, once
after enabling address line 20 (A20). Each test runs for about two seconds and
reports work per second; higher is better. The last line says how closely the
two independent clocks (CPU timestamp counter, BIOS timer tick) agreed; more
than a few tens of milliseconds means that VM lost track of time under load.
A full run takes about 35 seconds.

## Results: version 2, 2026-12-15

Same Windows machine, Windows hypervisor enabled, VirtualBox in turtle mode.
One run each; clocks agreed within 5 ms (vslop) and 13 ms (VirtualBox).
Screenshots: `results/vslop-v2.png`, `results/virtualbox-v2.png`. vslop has no A20 gate (always on), so its two passes are the
same thing twice; they differ by under 1%, which is the run-to-run noise.
VirtualBox booted with A20 off.

| test   | unit     |     vslop | VirtualBox, as booted (A20 off) | VirtualBox, A20 on |
|--------|----------|----------:|--------------------------------:|-------------------:|
| cpu    | k-iter/s |   703,632 |                           3,538 |            705,876 |
| memory | MB/s     |    17,076 |                          11,706 |             16,569 |
| cpuid  | calls/s  | 2,310,297 |                       5,964,863 |          5,493,832 |
| port   | calls/s  |   342,381 |                       7,310,566 |          6,674,038 |
| bios   | calls/s  |   310,136 |                         149,180 |          6,392,138 |
| text   | chars/s  |   309,182 |                          40,282 |             16,511 |
| video  | fills/s  | 2,193,030 |                           5,320 |              5,209 |
| disk   | KB/s     | 1,253,915 |                          68,041 |             35,306 |

Established by this run:

- **A20 is the switch.** With A20 off VirtualBox interprets everything
  (`cpu` 200x slower than vslop). Turn A20 on and its `cpu` and `memory`
  match vslop to within 3%: both are then running the guest natively on the
  same hypervisor. A guest that leaves A20 off - plain DOS without HIMEM,
  boot loaders, anything early in boot - gets the 200x-slower mode.
- **vslop's weak spot is the cost of leaving the guest.** Every port write
  and every BIOS call costs it about 3 microseconds (342k and 310k per
  second: the same number, because a vslop BIOS call *is* one exit).
- **VirtualBox's BIOS key poll needs no exit at all** once it runs natively:
  6.4 million per second, 20x vslop. The earlier expectation that vslop would
  win the BIOS tests was wrong for this call.
- **vslop wins where VirtualBox has to emulate hardware per access**: text
  output 19x, direct video memory 420x, floppy reads 35x (A20-on column).

Inferred, not established: VirtualBox's `port` and `cpuid` rates with A20 on
(150-180 ns each) are still too fast to be real exits - vslop's hypervisor-
answered CPUID takes 430 ns on the same machine - and are nearly identical
to its interpreted rates. That fits VirtualBox noticing a loop that exits
constantly and keeping it in its interpreter instead, but nothing here
proves that is the mechanism.

Done since (2026-12-15, now `src/bios/bios_fast.S`): the INT 16h key poll, shift-flags
call and INT 1Ah tick count are now answered inside the guest, with no exit.
`vslop -nofast` gives the old behaviour.

## Results: vslop with the BIOS fast path, 2026-12-15

Same machine, vslop on Windows + WHP, default settings. Copied from the
console (the benchmark's COM1 output, which vslop prints on stderr). Clocks
agreed within 1 ms.

| test   | unit     | as booted |     A20 on | before the fast path |
|--------|----------|----------:|-----------:|---------------------:|
| cpu    | k-iter/s |   694,287 |    680,738 |              703,632 |
| memory | MB/s     |    17,039 |     16,711 |               17,076 |
| cpuid  | calls/s  | 2,308,948 |  2,278,148 |            2,310,297 |
| port   | calls/s  |   332,135 |    332,457 |              342,381 |
| bios   | calls/s  | 10,181,718 | 10,069,170 |              310,136 |
| text   | chars/s  |   301,740 |    299,494 |              309,182 |
| video  | fills/s  | 2,140,591 |  2,128,225 |            2,193,030 |
| disk   | KB/s     | 1,219,513 |  1,213,057 |            1,253,915 |

- `bios` is 33x faster, and now ahead of VirtualBox's 6.4 million with A20
  on (1.6x).
- The other seven are 1-3% lower than the earlier run. They all moved the
  same way, including `cpu` and `memory`, which the change cannot affect, so
  that reads as run-to-run variation (machine load) rather than a cost of
  the fast path. One run each; not enough to say more.
- `bootdemo.img` and FreeDOS still boot and take typing normally.
- Side result: the console capture shows vslop's COM1 output works on WHP.

## Results: version 1 (single pass), 2026-12-15

Kept for the record; version 2 repeats and explains it.

Same Windows machine, Windows hypervisor enabled, VirtualBox in turtle mode.
One run each. Version 1 had a single pass (as booted). Clocks agreed within
10 ms on both. Screenshots: `results/vslop-v1.png` and
`results/virtualbox-v1.png`.

| test   | unit      |     vslop | VirtualBox | vslop / VirtualBox |
|--------|-----------|----------:|-----------:|-------------------:|
| cpu    | k-iter/s  |   696,762 |      3,531 | 197x faster        |
| memory | MB/s      |    17,050 |     11,772 | 1.4x faster        |
| cpuid  | calls/s   | 2,328,816 |  5,833,350 | 2.5x slower        |
| port   | calls/s   |   343,023 |  7,160,475 | 21x slower         |
| bios   | calls/s   |   310,369 |    148,957 | 2.1x faster        |
| text   | chars/s   |   309,646 |     40,222 | 7.7x faster        |
| video  | fills/s   | 2,199,352 |      5,231 | 420x faster        |
| disk   | KB/s      | 1,251,596 |     67,674 | 18x faster         |

What these say:

- **VirtualBox was not using the hypervisor for this code.** It answered a
  port write in 140 ns and a CPUID in 170 ns. A real exit to a user-mode VM
  program costs microseconds (vslop's `port`: 2.9 us each), so those cannot be
  exits. Together with plain arithmetic running 197x slower than native, the
  consistent reading is that VirtualBox interpreted every instruction in
  software (roughly 20 million instructions per second). In an interpreter an
  I/O instruction costs the same as an add, which is why it "wins" `cpuid`
  and `port`.
- **vslop ran the guest at native speed**: 6 CPU cycles per loop iteration is
  what that loop costs on bare metal.
- `memory` is close because an interpreter can do a whole `rep movs` with one
  host memory copy.
- `video`: VirtualBox routes every write to text memory through its display
  emulation; in vslop it is ordinary RAM.
- `disk`: both read from the host's file cache; this measures the path, not a
  disk.

Why VirtualBox interprets here is not established. The leading suspect is
A20: a PC boots with A20 off, plain DOS leaves it off, and VirtualBox's
Hyper-V backend is believed to fall back to its interpreter while A20 is off.
(vslop has no A20 gate at all; it is always on.) Version 2 adds the second
pass to test exactly that. If VirtualBox's `cpu` figure jumps to vslop's
level in the "A20 on" column, that is the cause, and that column becomes the
like-for-like comparison of the two programs on the same hypervisor. Either
way the "as booted" column stays relevant: it is what a DOS guest gets.

## Reading the comparison honestly

- These are single runs on one machine. Repeat two or three times with the
  machine idle before quoting numbers.
- The benchmark is real-mode code using the BIOS (in 2026-12-15 the one kind
  of guest vslop could run). It says little about Windows or Linux guests,
  which both programs run now; docs/compare.html has a later 64-bit
  benchmark (against VMware and QEMU, not VirtualBox).
- `bios`, `text` and `disk` are not like for like: vslop answers a BIOS call
  directly in the host with one exit, VirtualBox runs real BIOS code against
  emulated hardware. That advantage disappears for any guest that stops
  calling the BIOS (every protected-mode OS).
- Floppy speed says little about hard disk speed.

## Verified so far

- Version 1: ran to completion under vslop (Windows + WHP) and VirtualBox.
- Version 2: ran to completion under vslop (Windows + WHP), VirtualBox
  (where it detected A20 off at boot and enabled it), and QEMU.

## Building

    make build/vslbench.img

Needs gcc and binutils on x86 Linux. `boot.S` holds the boot sector and the
workloads (hand-written so the compiler can't change what is measured);
`bench.c` does timing and reporting.

## vslbench64 - the 64-bit benchmark OS

`make bench64` builds `build/vslbench64.iso`, a small 64-bit operating
system that boots on its own (no drivers, no Linux), runs a fixed set of
tests on every CPU and prints the results, and `vslbench-host` (Linux) /
`vslbench-host.exe` (Windows), which runs the same CPU and memory tests
with the same code on the host. Everything lands in
`build/vslbench64-out/` with `compare64.py` and `HOWTO.txt` (the short
version of this section). Not part of `make all` or the release zips
(owner, 2026-12-24). Sources: `bench/b64/`, `bench/compare64.py`; test:
`tests/test_vslbench64.sh`.

### What it is

- **Boot:** one hybrid image. With a BIOS it boots as a CD (El Torito,
  no emulation) or as a disk (the same file written to a USB stick or
  attached as a hard disk: its sector 0 is an MBR). With UEFI it boots
  `EFI/BOOT/BOOTX64.EFI` from the CD's EFI image or the disk's EFI
  partition; Secure Boot must be off (not signed). The UEFI part needs
  MinGW-w64 at build time; without it the ISO is BIOS-only.
- **The OS:** long mode, identity paging with 2 MB pages up to the end of
  RAM (at most 64 GB) plus a 64 MB region with 4 KB pages for the TLB
  test, IDT and exceptions, the local APIC (x2APIC when the CPU offers
  it), every CPU from the ACPI MADT started with INIT-SIPI-SIPI.
- **Time:** the TSC, calibrated against the ACPI PM timer (or the PIT
  without ACPI), median of three 100 ms runs. As in vslbench v1, a second
  clock checks it over the whole run: the CMOS clock's seconds, taken at a
  seconds edge at the start and at the end ("clock_check"; more than a few
  tens of milliseconds means the VM lost time under load).
- **Output:** VGA text (BIOS) or the GOP framebuffer (UEFI), and COM1. At
  the end the screen shows a table of all results; COM1 gets the results
  block, which `compare64.py` reads.
- **Each test** repeats a fixed unit for about 2 s (latencies and the
  multi-CPU steps 1 s) and reports units per second or nanoseconds per
  unit. The workloads are hand-written assembly (`bench/b64/work.S`, the
  same file in the OS and the host tool). Each test runs on its own: an
  exception or a hang (APIC-timer watchdog) is reported as `fault` or
  `timeout` for that test and the run goes on. A run takes about two
  minutes.
- **Memory:** give the VM 1-2 GB; `lat_256m` needs about 300 MB free, and
  reports n/a when there is not enough.

### The tests

| test | unit | what it measures |
|---|---|---|
| int_alu | Mop/s | 24 integer operations in 8 independent chains per iteration |
| int_muldiv | ns | one link of a dependent 64-bit multiply + divide chain |
| branch | Mbr/s | unpredictable conditional branches (a random number decides) |
| fp_sse2 | MFLOP/s | packed-double SSE2 multiply and add, 8 chains |
| fp_avx2 | MFLOP/s | 256-bit FMA, 10 chains (n/a without AVX2+FMA) |
| crc32c | MB/s | the SSE4.2 CRC32 instruction over a 16 KB buffer |
| mem_read, mem_write | MB/s | 16-byte loads / stores over 64 MB |
| mem_copy | MB/s | `rep movsb` of 32 MB |
| lat_4k ... lat_256m | ns | a random pointer chase over a 4 KB to 256 MB working set |
| tlb_4k | ns | one load per 4 KB page over 64 MB, pages in random order, 4 KB pages: nearly every load misses the TLB and walks the page tables (under a hypervisor, both levels) |
| tlb_2m | ns | the same pattern on 2 MB pages: the difference to tlb_4k is the page walk |
| cpuid, rdtsc | ns | one CPUID (always a VM exit) / one RDTSC (normally none) |
| pf_os | ns | host only: first touch of a fresh page (the OS's fault path and zeroing) |
| rdmsr_apicbase | ns | RDMSR of IA32_APIC_BASE (intercepted by every hypervisor) |
| pio_in, pio_out80 | ns | IN from port 230h (no device) / OUT to port 80h |
| pmtimer_read | ns | IN from the ACPI PM timer (an emulated device) |
| mmio_ioapic | ns | a read of the I/O APIC's data window |
| mmio_hole_rd, mmio_hole_wr | ns | a read / write at FEF00000h, where no machine has a device |
| hpet_read | ns | a read of the HPET counter (n/a without HPET; vslop has none) |
| hlt_wake | ns | APIC timer armed to fire at once, then HLT: a sleep/wake round trip |
| irq_timer | ns | how late the APIC timer interrupt arrives (TSC-deadline mode when offered, else one-shot measured from after the count write, which may read negative) |
| self_ipi | ns | an IPI to the same CPU until its handler ran |
| ipi_rt_spin, ipi_rt_hlt | ns | an IPI to a second CPU and its IPI back; that CPU spinning / halted (n/a with one CPU) |
| pf | ns | a page fault on an unmapped address, handler skips the instruction: no VM exit with nested paging |
| int3 | ns | a breakpoint exception and IRET |
| cr3_write, invlpg | ns | reloading CR3 / INVLPG of one page |
| smp_alu_N, smp_read_N | Mop/s, MB/s | int_alu and a 16 MB read per CPU, on 1, 2, 4, ... and all CPUs at once (the total) |
| net_ping_gw | us | ICMP echo to the NAT's gateway, round trip (answered by the VM program's NAT itself) |
| net_udp_rtt | us | a 64-byte UDP echo with `vslbench-host -net-server`, round trip |
| net_udp_tx_pps | pkt/s | 64-byte datagrams to the server, as many as arrive there, per second |
| net_udp_tx_mbps | Mbit/s | the same with 1400-byte datagrams (payload bytes counted at the server) |
| net_udp_rx_mbps | Mbit/s | the server sends 1400-byte datagrams for the test's time; what the guest receives |
| net_doorbell | ns | one write of the card's transmit doorbell (TDT / virtio notify) with nothing queued: the cost of one exit to the card's emulation |
| lost_1cpu | % | one CPU spins on the TSC with interrupts off; the share of time in steps over 20 us (time the host kept the CPU: exits, the vCPU thread waiting for a core or a lock); the median of three runs |
| lost_allcpu | % | the same on every CPU at once; the median of three runs |
| stall_max_allcpu | us | the longest such step on any CPU, over all three all-CPU runs |
| gpu_cmd_rt | ns | a virtio GPU (1AF4:1050) GET_DISPLAY_INFO, polled: notify to answer (n/a without a virtio GPU) |
| gpu_fence_rt | ns | the same command fenced |
| gpu3d_submit_post | ns | how long the notify of an empty SUBMIT_3D keeps the guest CPU, the renderer idle before each one (an untimed fenced command after each submit); n/a without the VIRGL feature (vslop `-gpu3d on`) |
| gpu3d_submit_rt | ns | an empty SUBMIT_3D to its fence's answer (n/a without VIRGL) |
| disk_rd4k_qd1 | us | a 4 KB read at a random place in the test area, one at a time (queue depth 1), through the OS's own AHCI, NVMe or virtio-blk driver (n/a without a marked test disk: "The disk tests" below) |
| disk_rd4k_iops | IOPS | the same run as reads per second |
| disk_wr4k_flush | us | a 4 KB write at a random place, then a flush, waited for |
| disk_seq_rd, disk_seq_wr | MB/s | sequential 1 MB requests (or the largest the controller takes) through the test area; the write's time includes a flush at the end |
| disk_doorbell | ns | one write of the controller's doorbell with no new request (PxCI, the NVMe submission queue tail, the virtio notify): one exit to its emulation |

The lost-time rows run three times each (since 0.6.4): one burst of host
activity during a run then moves the median little, while the longest
stall of the three is kept, since one long stall is what a user notices.
`make bench64` also builds vslbench64-monitor.iso, which runs the
lost-time test once a second without end (HOWTO.txt "Monitor"): boot it,
load the host (a browser download, another VM) and watch what the guest
loses; vslop's `-priority` values were compared that way.

The pure CPU tests (int_alu to crc32c, the smp_alu_N) should match the
host: a hardware-assisted VM runs that code natively, so a difference
there is the VM program's overhead (or a CPU feature it hides). Memory
tests show nested paging (tlb_4k). The exit tests are where VM programs
differ by large factors, depending on where each exit is answered: in the
hypervisor, in a host kernel module, or in a user-mode program such as
vslop.

### Regression rows

The exit tests, lost_* / stall_max_allcpu and gpu3d_* are there so a
later change to vslop that makes the guest slower shows in a run: what an
exit costs, how much CPU time the guest loses to the host, and how long a
3D submit holds the guest's CPU. Compare a run before and after a change
with `bench/compare64.py`. The website's comparison page,
`docs/bench64.html`, is made from the result files in
`bench/results/HOST/` (`columns.txt` names the columns):
`python3 bench/page64.py bench/results/amd-7800x3d > docs/bench64.html`.
Owner's runs (2026-12-26, Windows hosts):

| host | lost_allcpu | stall_max_allcpu | gpu3d_submit_post | gpu3d_submit_rt |
|---|---|---|---|---|
| AMD 7800X3D | 0.6% | 150-260 us | 8 us | 235 us |
| Intel i5-8250U | | | 196 us before the asynchronous 3D submit change, 16 us after | |

### The network tests

The benchmark OS drives the VM's network card itself, polling (no
interrupts; receiving costs no exit, sending one doorbell write per
frame, as a driver without batching):

- Intel e1000 family, legacy descriptors: 82540EM (8086:100E: VirtualBox
  "Intel PRO/1000 MT Desktop", QEMU `e1000`), 82545EM (100F: VMware
  `e1000`, VirtualBox "MT Server"), 82543GC (1004: VirtualBox "T Server"),
  82574L (10D3: vslop's `model=e1000e`, VMware `e1000e`, QEMU `e1000e`);
- virtio-net, modern (1AF4:1041: vslop's default card, QEMU) and legacy
  (1AF4:1000 without virtio 1 capabilities: VirtualBox "Paravirtualized
  Network").

Anything else (VMware's vmxnet3, Hyper-V's synthetic or legacy adapter,
real hardware's other cards) reports `n/a no supported NIC`; the other
tests are unaffected. The card, address and server appear as `net_nic`,
`net_ip`, `net_server` env lines.

The guest gets its address by DHCP from the NAT (10.0.2.15 in vslop, QEMU
and VirtualBox; 192.168.x.128 and up in VMware; 10.0.2.15/24 with gateway
10.0.2.2 if nobody answers) and looks for the server with a HELLO to the
gateway, the DHCP server, .1 and .2 of its subnet and 192.0.2.1; the
first that answers is used. If none does, the server tests report
`n/a no server` and net_ping_gw and net_doorbell still run.

The server, on the host (Linux or Windows):

    vslbench-host -net-server            (UDP 5201 on 127.0.0.1)

It prints a line per guest and per test and runs until Ctrl+C. It
listens on 127.0.0.1 only, which is where vslop, QEMU and VirtualBox NAT
send the guest's 10.0.2.2. Windows asks no firewall question for that.
How each VM program reaches it:

- **vslop:** `-net user,redirect=192.0.2.1:5201-5201` (the guest's
  datagrams to 192.0.2.1:5201 go to this computer's 127.0.0.1:5201, and
  the guest reaches nothing else here), or `-net user,restrict=hostonly`
  (10.0.2.2 is 127.0.0.1, as is everything listening there). Default
  card virtio-net; `,model=e1000e` for the e1000e.
- **QEMU:** `-nic user,model=e1000` (or `e1000e`, `virtio-net-pci`):
  10.0.2.2 is 127.0.0.1 by default.
- **VirtualBox:** Network, Attached to NAT, Adapter Type "Intel PRO/1000
  MT Desktop" or "Paravirtualized Network (virtio-net)". Since 6.1.28
  10.0.2.2 reaches 127.0.0.1 only after
  `VBoxManage modifyvm VMNAME --nat-localhostreachable1 on` (VM powered off).
- **VMware Workstation:** Network Adapter NAT. VMware's NAT does not
  forward to 127.0.0.1; the guest reaches the host's VMnet8 adapter
  directly instead (the `.1` of the VMnet8 subnet, `ipconfig` shows it as
  "VMware Network Adapter VMnet8"). Start the server on that address and
  name the subnet whose guests may use it:

      vslbench-host -net-server -bind 192.168.80.1 -allow 192.168.80.0/24

  Windows Firewall asks once whether vslbench-host may communicate: the
  VMnet8 network is usually "Public", so tick "Public networks" (or allow
  it in Windows Defender Firewall, "Allow an app"). Without -allow a bound
  address is refused, 0.0.0.0 always. The card: the VM's `.vmx` file,
  `ethernet0.virtualDev = "e1000"` (82545EM, VMware's default for "Other
  64-bit") or `"e1000e"`; not `vmxnet3`.

The host's own run (`vslbench-host > host.txt`) measures the same UDP
tests over 127.0.0.1 against a server thread of its own: compare64.py
then shows each VM's net rows against that loopback baseline (`-nonet`
leaves them out).

The protocol (`bench/b64/netproto.h`): a HELLO gets a random cookie for
the sender's address and port; every other request must carry it. No
answer is larger than its request except the receive test's stream,
which needs the cookie, so a forged source address cannot aim the server
at a third party.

Reading the net rows: through a NAT every datagram passes a user-mode
program on the host (vslop, QEMU's slirp, VirtualBox's NAT, VMware's
vmnat), so these numbers are mostly that program's speed, plus the
card's exit cost (net_doorbell). One run of each in a nested development
VM, 0.15 s per test, is not a measurement; the owner's Windows runs are.

### The disk tests

The benchmark OS has its own drivers for three disk controllers, so
every VM is measured through the same guest driver and the difference is
the VM's own disk path (bench/b64/blk.c, the tests in bench/b64/disk.c):

- **AHCI** (SATA): any port with an ATA disk; ATAPI drives (the boot CD)
  are skipped. READ/WRITE DMA EXT and FLUSH CACHE EXT; the wait is on the
  received FIS in memory, then one PxCI read.
- **NVMe:** namespaces 1-4 of each controller, one I/O queue pair; Read,
  Write, Flush; the request size is limited by the controller's MDTS
  (QEMU 512 KB).
- **virtio-blk:** modern (1AF4:1042, or 1001 with the virtio 1
  capabilities) and legacy (1001 with only the I/O BAR, e.g. QEMU's
  `disable-modern=on`); IN, OUT, FLUSH, segments as `size_max` and
  `seg_max` allow.

All three are polled with the controller's interrupts off, one request at
a time; `disk_req` says how many register accesses (exits) one request
costs: AHCI and NVMe 2, virtio-blk 1. IDE disks, SCSI controllers
(VMware's LSI and pvscsi, VirtualBox's virtio-scsi) and Hyper-V's
synthetic disks are not driven: the rows say n/a.

**Only a test disk is written.** `vslbench-host -make-disk FILE SIZE`
(16M to 4T, e.g. `1G`) makes an empty disk whose first sector carries a
marker (bench/b64/diskmark.h: a magic string, a random id, the test
area's place and size, a checksum): `FILE.img` (any other name too) a
sparse raw image, `FILE.vdi` a dynamic VirtualBox image, `FILE.vmdk` a
VMware descriptor with a raw `FILE-flat.vmdk`. It never overwrites a
file. The benchmark OS reads the first sector of every disk it finds and
uses the first one with a valid marker; every other disk is left alone
and named with its reason in the `disk_skipped` env line (a disk without
the marker, the CD, a disk whose size does not match its marker). On the
test disk it writes only the test area (from 1 MB on) and a fill record
at 64 KB, never the marker; the boot medium is never touched. Without a
marked disk every disk row says `n/a no marked test disk` and the run is
as fast as before.

**Fill once:** before measuring, the test area the rows use (the first
1 GB of it at most) is written through once: a growing `.vdi`, `.vmdk`
or sparse file is slower on its first write to a block, which is not what
the rows should show. The fill record then remembers it, so later runs
of the same disk skip it (`disk_fill` says which).

**The host's own disk:** `vslbench-host -disk-bench FILE` times the same
rows on a raw test disk (a `.img` from -make-disk or a `-flat.vmdk`;
not a `.vdi`, whose blocks are not in place). `-cache none` (the default)
bypasses the host's file cache (Linux `O_DIRECT`, Windows
`FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH`), `-cache host` goes
through it; `disk_cache` says which. `-disk FILE` adds the rows to a full
`vslbench-host` run; without it they say `n/a needs -disk FILE`.

**The VMs' host cache:** VMware and VirtualBox cache a disk in host
memory by default, as do vslop (it writes through the host's file
cache; NVMe and virtio-blk pass the guest's flush on to the host disk)
and QEMU with `cache=writeback`. Reads the
host has in memory never reach the disk, so those rows measure RAM and
the VM's path to it. Where the VM allows it, measure with the host cache
off too, and write the setting in the comparison page's column note
(columns.txt). How to attach the test disk in each VM: bench/b64/HOWTO.txt
"Disk tests".

Env lines: `disk_ctrl` (controller, PCI id and place, port or namespace,
driver), `disk_model`, `disk_capacity`, `disk_area` (used and total test
area, the marker's id), `disk_req` (request sizes, flush, register
accesses per request), `disk_fill`, `disk_skipped`; the host's
`disk_cache`.

### The results block

    VSLBENCH64 v1 begin
    VSLBENCH64 v1 env KEY VALUE...          (where, boot, cpus, cpu, hv_bit,
                                             hv_vendor, tsc_mhz, tsc_ref, apic,
                                             apic_timer_mhz, tsc_deadline, hpet,
                                             mem_mb, pages, seconds, clock_check)
    VSLBENCH64 v1 result NAME UNIT VALUE    (a number, or n/a / fault / timeout
                                             and a reason)
    VSLBENCH64 v1 end

`hv_vendor` is CPUID leaf 40000000h's 12-byte signature (`KVMKVMKVM`,
`Microsoft_Hv`, `VBoxVBoxVBox`, ...); `hv_bit` is CPUID.1:ECX[31], the
"hypervisor present" bit. vslop clears that bit (the guest sees plain
hardware) unless `-hyperv` is on.

### Running it

Capture COM1 to a file in each VM program; the screen shows the same
table at the end.

- **vslop:** with the built-in BIOS COM1 is on stderr, with `-bios` it is
  on stdout (a firmware's console). Windows, from `cmd.exe`:

      vslop -cdrom vslbench64.iso -boot d -m 2048 -smp 4 -net user,redirect=192.0.2.1:5201-5201 2> vslop-bios.txt
      vslop -bios OVMF.fd -cdrom vslbench64.iso -m 2048 -smp 4 -net user,redirect=192.0.2.1:5201-5201 > vslop-uefi.txt

  (`-net ...` for the network tests, with `vslbench-host -net-server`
  running; without a card they report n/a.)

  Close the window when the screen says "Done.". vslop also writes one
  line per unclaimed memory read (the `mmio_hole_rd` test; it stops after
  eight) to the same stream; compare64.py skips them.
- **VirtualBox:** a new VM, type Other / Other (64-bit), 2048 MB, no disk;
  attach the ISO to the optical drive; Serial Ports: Port 1 enabled, COM1,
  Port Mode "Raw File", a path such as `C:\bench\vbox.txt`; System:
  processors as wanted, "Enable EFI" for the UEFI path. Power the VM off
  after "Done.". The status bar's turtle icon says VirtualBox is running
  on the Windows hypervisor.
- **Hyper-V:** Generation 1: a DVD drive with the ISO. Generation 2:
  Security: Secure Boot off, then the ISO on a DVD drive. COM1 for either:
  `Set-VMComPort -VMName NAME -Number 1 -Path \\.\pipe\b64`, and a client
  that logs the pipe to a file (PuTTY: Serial, line `\\.\pipe\b64`,
  Session logging), started before the VM.
- **QEMU:** `qemu-system-x86_64 -accel kvm -cpu host -m 2048 -smp 4 -cdrom
  vslbench64.iso -serial file:qemu.txt` (Windows: `-accel whpx`; UEFI: add
  `-bios OVMF.fd`). The normal build halts at the end; quit QEMU then.
- **Real hardware:** write the ISO to a USB stick (`dd`, or Rufus in "DD
  image" mode) and boot it, legacy or UEFI (Secure Boot off). Results on
  the screen (and COM1 if the machine has one). After "Done.", S powers
  off and R restarts (PS/2 keyboard only).
- **VMware Workstation:** a new VM, "I will install the operating system
  later", Other / Other 64-bit, 2048 MB; CD/DVD: the ISO; Add... Serial
  Port, "Use output file" (e.g. `C:\bench\vmware.txt`); Network Adapter:
  NAT. Options, Advanced, Firmware type: BIOS or UEFI (Secure Boot off).
  For the network tests see "The network tests" above.
- **The host:** `vslbench-host > host.txt` (`-quick`: 0.2 s per test;
  `-t SECONDS`; `-cpus N`). Same CPU and memory tests on every CPU; of the
  mechanisms only CPUID, RDTSC and a page fault (pf_os) are reachable from
  a process, the rest print n/a. On Windows with the hypervisor on, the
  host OS itself runs in the root partition: its CPUID is intercepted too,
  which the cpuid row shows. Linux: memory with transparent huge pages
  where the kernel allows them; Windows: 4 KB pages.

### Comparing

    python3 bench/compare64.py host.txt vslop-bios.txt vbox.txt

prints one row per test and one column per file (the first file is the
baseline): each value, and its ratio to the baseline oriented so that
above 1 is better. `--markdown` prints a Markdown table, `--label NAME`
(once per file) names the columns. It reads the last complete results
block in each file and ignores everything else.

Reading it honestly:
- Run each two or three times with the machine idle; single runs vary by
  several percent, more on a laptop that changes clock speed.
- The host tool and the OS run the same instructions but not on the same
  memory: the OS maps its test memory with 2 MB pages, the host tool gets
  whatever pages the OS gives it. Compare `tlb_4k` (4 KB pages on both)
  for paging cost; the `lat_*` rows differ partly because of page size.
- The exit tests measure one mechanism in a tight loop. A real guest's
  speed depends on how often it takes each one.
- A run inside a VM that itself runs on a hypervisor (nested) shows every
  exit tens of times slower than on the host machine: the numbers below
  from the development VM are like that.

### Results so far

Verified so far (2026-12-24, on the Linux development machine, which is
itself a vslop guest on the owner's Windows/WHP laptop, Intel Core i5-8250U,
4 vCPUs; KVM there is nested):

- vslop 0.6.0 on KVM, built-in BIOS: CD at -smp 1, 2 and 4; the same ISO
  as a hard disk (`-hda`, the MBR path).
- vslop on KVM with OVMF (UEFI): CD at -smp 2 and 4.
- QEMU 6.2 with KVM: BIOS and OVMF, as a CD and as a raw disk (the MBR
  EFI partition), -smp 2 and 4.
- vslbench-host on Linux; vslbench-host.exe under Wine.
- Every test reported a value (or an n/a it may report) in every run, the
  clock check stayed within 12 ms over 70-95 s, and compare64.py read
  every file.

Network tests (2026-12-25, same machine, quick build): vslop on KVM with
virtio-net and e1000e, BIOS and OVMF, through `redirect=` and through
`restrict=hostonly`; QEMU 6.2 with KVM: e1000, e1000e, virtio-net
transitional (modern and, with `disable-modern=on`, legacy) and modern
only, BIOS and OVMF; a build that maps every card through the window
above the identity map; no card (n/a no supported NIC); no server (n/a no
server). In this nested VM QEMU's modern virtio-net needs
`ioeventfd=off`: with it the notify write comes back as #UD (probably KVM here
trusts an instruction length the outer hypervisor does not fill in);
legacy virtio and the e1000s are not affected.

Disk tests (2026-12-27, the AMD development machine, nested KVM, quick
build, test disks on ext4): vslop with AHCI (behind a disk without the
marker), NVMe and virtio-blk, built-in BIOS and OVMF; QEMU 6.2 with KVM:
AHCI, NVMe, virtio-blk modern only, transitional and legacy; a disk
without the marker refused and byte-identical afterwards; vslbench-host
-make-disk (.img, .vdi, .vmdk read back by qemu-img) and -disk-bench on
Linux, and vslbench-host.exe under Wine. Seen there: vslop's AHCI flush
returns at once (FLUSH CACHE EXT does not reach the host disk:
disk_wr4k_flush about 40 us, against 700-900 us for its NVMe and
virtio-blk, whose flushes do).

Not run yet: vslop on WHP, VirtualBox, VMware, Hyper-V (Gen 1 or Gen 2), real
hardware, and vslbench-host.exe on real Windows (the disk tests included).

No performance figures are quoted here yet. In the nested development VM,
which was also busy with other work, even the CPU-only tests varied by 2-3x
between runs, and every exit costs 15-100 us (the outer hypervisor handles
each one). Figures from the owner's Windows machine are the first ones
worth publishing.
