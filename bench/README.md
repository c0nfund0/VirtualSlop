# vslbench - benchmark boot image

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
