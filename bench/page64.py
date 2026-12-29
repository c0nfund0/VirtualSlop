#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""page64.py - the website's vslbench64 comparison page from result files.

  python3 bench/page64.py bench/results/amd-7800x3d > docs/bench64.html

DIR holds one result file per VM (the VSLBENCH64 v1 lines of its serial
log, as compare64.py reads them) and DIR/columns.txt, one column a line:

  LABEL | FILE | NOTE

The first column is vslop; every other column gets, in each row, an arrow
saying how that VM compares with vslop: up and green where it is better
than vslop, down and red where it is worse, flat and grey within 5%, the colour and
the angle growing with the ratio up to 4x. A column whose FILE is "-" is
shown as not run yet. Lines starting with # are comments; "title: TEXT",
"about: HTML" and "memory: TEXT" set the page's host description.

Every test has an importance (3: you feel it, 2: some workloads, 1: little
effect) and a note on what it affects, shown on hover; the group summary
weighs the tests by importance.

Standard library only; the result files are data, and everything taken
from them is escaped.
"""
import html
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from compare64 import parse, ratio, fmt, higher  # noqa: E402

EVEN = math.log(1.05)   # within 5%: even
FULL = math.log(4.0)    # 4x or more: full colour, steepest arrow
CLAMP = 10.0            # one test counts at most 10x in a group's summary

IMP = {3: "you feel it", 2: "matters for some work", 1: "little effect"}

# (name, short description, importance, what it affects)
GROUPS = [
    ("Guest code", "the guest's own instructions and memory, run directly by the processor", [
        ("int_alu", "integer arithmetic", 1, "Plain CPU work runs directly on the processor in every VM, so all of them should be within a few percent of each other. It matters for compiling and compressing, but it does not tell the VMs apart."),
        ("int_muldiv", "integer multiply and divide", 1, "Plain CPU work: the same in every VM, give or take noise."),
        ("branch", "branches", 1, "Plain CPU work: the same in every VM, give or take noise."),
        ("fp_sse2", "floating point, SSE2", 1, "Plain CPU work: the same in every VM, give or take noise."),
        ("fp_avx2", "floating point, AVX2 and FMA", 2, "Needs the VM to pass the processor's AVX2 and FMA on to the guest. A VM that hides them makes games, video, compression and machine learning code fall back to slower paths, or refuse to run."),
        ("crc32c", "CRC32C instruction (SSE4.2)", 1, "Needs SSE4.2 passed on to the guest; storage and network software uses it for checksums."),
        ("mem_read", "memory read", 1, "Memory bandwidth: the guest uses the RAM directly in every VM, so differences are small."),
        ("mem_write", "memory write", 1, "Memory bandwidth: the guest uses the RAM directly in every VM, so differences are small."),
        ("mem_copy", "memory copy", 1, "Memory bandwidth: the guest uses the RAM directly in every VM, so differences are small."),
        ("lat_4k", "memory latency, 4 KB working set", 1, "Processor cache latency: the same hardware in every VM."),
        ("lat_256k", "memory latency, 256 KB", 1, "Processor cache latency: the same hardware in every VM."),
        ("lat_16m", "memory latency, 16 MB", 1, "Cache and memory latency: the same hardware in every VM."),
        ("lat_256m", "memory latency, 256 MB", 1, "RAM latency including the VM's second level of page tables: large-page guest memory helps here."),
        ("tlb_4k", "TLB miss, 4 KB pages", 2, "The cost of a page-table walk through both the guest's and the VM's page tables. Programs that touch a lot of memory pay it often (databases, browsers with many tabs)."),
        ("tlb_2m", "TLB miss, 2 MB pages", 1, "As above with large pages in the guest; usually cheap in every VM."),
        ("rdtsc", "reading the time stamp counter", 1, "Reading the processor's clock; every VM lets the guest do it without an exit."),
    ]),
    ("Several CPUs", "the same work on 1, 2 and 4 guest CPUs at once", [
        ("smp_alu_1", "integer work, 1 CPU", 1, "One guest CPU's plain work; the same in every VM."),
        ("smp_alu_4", "integer work, 4 CPUs", 2, "All four guest CPUs at once: shows whether the VM really runs them in parallel on four host cores."),
        ("smp_read_1", "memory read, 1 CPU", 1, "One guest CPU's memory bandwidth."),
        ("smp_read_4", "memory read, 4 CPUs", 1, "Memory bandwidth with all four guest CPUs reading."),
    ]),
    ("Exits", "one guest access that the hypervisor or the VM program has to answer", [
        ("cpuid", "CPUID instruction", 1, "Every VM must answer CPUID itself. Operating systems use it mostly at start-up, so its cost rarely matters."),
        ("rdmsr_apicbase", "reading an MSR", 1, "A processor register the VM emulates; rare after start-up."),
        ("pio_in", "I/O port read", 2, "Older devices (IDE disks, the PS/2 keyboard, legacy timers) are driven through I/O ports. Each access stops the guest CPU until the VM program answers; thousands of them per second add up, but each one is far too short to see."),
        ("pio_out80", "I/O port write", 2, "As the port read: matters for older, emulated devices, not for paravirtual ones (virtio)."),
        ("pmtimer_read", "ACPI timer read (I/O port)", 2, "Some guests read their clock from this timer; then every clock read is an exit."),
        ("mmio_ioapic", "device register read (MMIO)", 2, "How emulated devices' registers are reached: network cards, disk controllers and the interrupt controller. Paravirtual devices need few such accesses."),
        ("mmio_hole_rd", "read of unclaimed memory", 1, "A read where no device is: guests do it while probing for hardware, mostly at start-up."),
        ("hpet_read", "HPET timer read", 2, "Some guests (older Windows) use the HPET as their clock; each read is an exit."),
        ("pf", "page fault in the guest", 1, "Handled by the guest itself; the same in every VM."),
        ("cr3_write", "address space switch", 2, "Every switch between processes; cheap when the processor's nested paging does the work."),
        ("invlpg", "TLB entry flush", 1, "The guest dropping one page translation; handled by the processor."),
    ]),
    ("Interrupts and timers", "how fast the guest hears of events: what an interactive desktop feels", [
        ("self_ipi", "interrupt to its own CPU", 2, "Guests send themselves interrupts to schedule deferred work; Windows does it often."),
        ("ipi_rt_spin", "interrupt round trip, busy CPU", 2, "One guest CPU asking another to do something (TLB flushes, waking a thread) while that CPU is running."),
        ("ipi_rt_hlt", "interrupt round trip, halted CPU", 3, "Waking an idle guest CPU to run a thread: happens whenever work moves between threads, e.g. when a program hands a frame to the compositor."),
        ("hlt_wake", "waking a halted CPU by timer", 3, "An idle desktop's CPUs are halted almost all the time. Every key press, mouse move, screen refresh and finished disk read first has to wake a halted CPU, so this delay is added to every reaction. Several milliseconds here is what makes a VM feel sluggish."),
        ("irq_timer", "timer interrupt", 3, "How late a timer the guest set arrives. Animations, smooth scrolling, video, sound and the scheduler all run on timers: a few milliseconds late makes them stutter."),
    ]),
    ("Smoothness", "a guest CPU spinning with interrupts off: how much of the time it did not run", [
        ("lost_1cpu", "time lost, 1 CPU", 3, "Time the guest CPU was taken away from the guest (the VM program working, the host scheduling something else). Felt as small hitches."),
        ("lost_allcpu", "time lost, every CPU at once", 3, "As above with every guest CPU busy at once."),
        ("stall_max_allcpu", "longest stall", 3, "The longest single gap: one long stall is a visible hitch, dropped frames or a sound crackle."),
    ]),
    ("Network", "to a UDP server on the host: through the VM's NAT, for VMware on its VMnet8 adapter", [
        ("net_ping_gw", "ping to the VM's gateway", 1, "To the VM's own virtual router, not the internet: the VM program's own network cost."),
        ("net_udp_rtt", "UDP round trip to the host", 3, "Every request-reply waits for it: DNS lookups, each step of loading a web page, typing in an SSH session, online games."),
        ("net_udp_tx_pps", "UDP packets sent", 2, "How many packets a second the VM can send: matters for servers and many small requests."),
        ("net_udp_tx_mbps", "UDP send rate", 2, "Upload speed through the VM's network."),
        ("net_udp_rx_mbps", "UDP receive rate", 2, "Download speed through the VM's network."),
        ("net_doorbell", "network card doorbell (one exit)", 2, "What the guest pays to tell the network card it has something to send."),
    ]),
    ("Disk", "the benchmark OS's own AHCI, NVMe or virtio-blk driver on an empty test disk; the column note says the VM's host cache setting", [
        ("disk_rd4k_qd1", "4 KB random read, one at a time", 3, "What starting a program, opening a file or loading a web page from the cache waits on: many small reads, each waited for before the next. The time one read takes through the VM's disk emulation to the host and back. With the VM's host cache on, a read the host has in memory never reaches the disk."),
        ("disk_rd4k_iops", "4 KB random reads per second", 2, "The same run as reads per second, one at a time."),
        ("disk_wr4k_flush", "4 KB write and flush", 3, "Databases, package installs and every program that saves a file safely write and then flush, and wait until the data is really on the disk. A VM whose flush does not reach the host disk shows a very small time here, and can lose data when the host loses power."),
        ("disk_seq_rd", "sequential read, large requests", 2, "Copying large files, reading a game's or a virtual machine's data: requests of 1 MB one after another."),
        ("disk_seq_wr", "sequential write, large requests", 2, "Writing large files (downloads, video, backups), with a flush at the end."),
        ("disk_doorbell", "disk controller doorbell (one exit)", 2, "What the guest pays to tell the disk controller it has a request: one exit to the VM's emulation. AHCI and NVMe use two register accesses per request, virtio-blk one."),
    ]),
    ("Graphics", "the virtio GPU; the 3D rows need a VM with virgl 3D", [
        ("gpu_cmd_rt", "2D command round trip", 2, "Each 2D screen update the guest sends waits for this answer."),
        ("gpu_fence_rt", "2D fenced command round trip", 2, "As above, for updates the guest waits on."),
        ("gpu3d_submit_post", "3D submit: time the guest CPU is held", 3, "How long the guest's CPU is stopped for each batch of 3D work it sends to the host GPU; paid many times per frame."),
        ("gpu3d_submit_rt", "3D submit round trip to its fence", 3, "How long until the guest hears its 3D work is done: it limits frame rates and makes the desktop feel slow when large."),
    ]),
]

FELT = ["hlt_wake", "irq_timer", "ipi_rt_hlt", "stall_max_allcpu", "net_udp_rtt", "disk_rd4k_qd1", "gpu3d_submit_rt"]

E = html.escape


def unit_html(u):
    return "&micro;s" if u == "us" else E(u)


def tone(adv):
    """(t in -1..1, CSS colour) for an advantage adv over vslop (>1 better)"""
    lg = math.log(adv)
    if abs(lg) < EVEN:
        return 0.0, "var(--mute)"
    t = max(-1.0, min(1.0, (abs(lg) - EVEN) / (FULL - EVEN))) * (1 if lg > 0 else -1)
    pct = round(45 + 55 * math.sqrt(abs(t)))
    return t, "color-mix(in oklab, var(--%s) %d%%, var(--mute))" % ("ok" if t > 0 else "bad", pct)


def arrow(adv, uid, size=22, who=""):
    """the arrow for VM who, adv = its advantage over vslop (>1: better than vslop)"""
    t, col = tone(adv)
    word = ("%s: about even with vslop" % who if t == 0 else "%s: %.2f\u00d7 %s than vslop"
            % (who, max(adv, 1 / adv), "better" if adv > 1 else "worse"))
    svg = ('<svg class="arw" viewBox="0 0 24 24" width="%d" height="%d" aria-hidden="true">'
           '<defs><linearGradient id="g%s" x1="0" x2="1" y1="0" y2="0">'
           '<stop offset="0" style="stop-color:var(--mute)"/><stop offset="1" style="stop-color:%s"/>'
           '</linearGradient></defs>'
           '<g transform="rotate(%.1f 12 12)"><path d="M2 10h12V5l8 7-8 7v-5H2z" fill="url(#g%s)"/></g></svg>'
           % (size, size, uid, col, -80 * t, uid))
    txt = "&asymp;" if t == 0 else "%.2f&times;" % max(adv, 1 / adv)
    return ('<span class="cmp" data-tip="%s">%s<span class="r" style="color:%s">%s</span></span>'
            % (E(word), svg, col, txt), t)


def dots(imp):
    return '<span class="imp i%d" aria-label="importance %d of 3: %s">%s</span>' % (
        imp, imp, IMP[imp], "&#9679;" * imp + '<span class="off">%s</span>' % ("&#9679;" * (3 - imp)))


def read_columns(d):
    cols, meta = [], {}
    with open(os.path.join(d, "columns.txt"), encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            k, sep, v = line.partition(":")
            if sep and k in ("title", "about", "memory") and "|" not in line:
                meta[k] = v.strip()
                continue
            p = [x.strip() for x in line.split("|")]
            while len(p) < 3:
                p.append("")
            run = parse(os.path.join(d, p[1])) if p[1] not in ("", "-") else None
            cols.append((p[0], run, p[2]))
    if not cols or cols[0][1] is None:
        sys.exit("page64.py: the first column (vslop) needs a result file")
    return cols, meta


def human(v, unit):
    """a value in ms or µs for the felt table"""
    if unit == "ns":
        v /= 1000.0
        unit = "us"
    if unit == "us" and v >= 1000:
        return "%.1f ms" % (v / 1000) if v < 10000 else "%.0f ms" % (v / 1000)
    if unit == "us":
        return ("%.1f" % v if v < 100 else "%.0f" % v) + " &micro;s"
    return E(fmt(v)) + " " + unit_html(unit)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    d = sys.argv[1]
    cols, meta = read_columns(d)
    vals = [({n: (v, t, u) for n, u, v, t in run[1]} if run else None) for _, run, _ in cols]
    info = {n: (desc, imp, tip) for _, _, tests in GROUPS for n, desc, imp, tip in tests}
    uid = [0]

    def nid():
        uid[0] += 1
        return uid[0]

    def adv_of(i, name):
        """column i's advantage over vslop in test name (>1: better than vslop)"""
        if vals[i] is None or name not in vals[0] or name not in vals[i]:
            return None
        v0, _, unit = vals[0][name]
        v = vals[i][name][0]
        return ratio(unit, v0, v) if v is not None and v0 is not None else None

    # the full table
    out = []
    for gname, gdesc, tests in GROUPS:
        rows = []
        for name, desc, imp, tip in tests:
            if name not in vals[0]:
                continue
            v0, t0, unit = vals[0][name]
            cells = []
            for i in range(len(cols)):
                if vals[i] is None:
                    cells.append('<td class="num dim">&ndash;</td>')
                    continue
                v, t, _ = vals[i].get(name, (None, "not measured", unit))
                if v is None:
                    why = t[4:] if t.startswith("n/a ") else t
                    cells.append('<td class="num dim">n/a<span class="sub">%s</span></td>' % E(why))
                    continue
                c = E(fmt(v))
                adv = adv_of(i, name) if i else None
                if adv:
                    c += arrow(adv, nid(), who=cols[i][0])[0]
                cells.append('<td class="num">%s</td>' % c)
            better = "higher is better" if higher(unit) else "lower is better"
            tipt = "%s. Importance: %s. %s" % (desc[0].upper() + desc[1:], IMP[imp], tip)
            rows.append('<tr><td class="t" tabindex="0" data-tip="%s">%s <code>%s</code> <span class="dim">%s</span></td>'
                        '<td data-tip="%s">%s %s</td>%s</tr>'
                        % (E(tipt), dots(imp), E(name), E(desc), better, unit_html(unit),
                           "&uarr;" if higher(unit) else "&darr;", "".join(cells)))
        if rows:
            out.append('<tr class="grp"><th colspan="%d">%s <span class="dim">&ndash; %s</span></th></tr>'
                       % (2 + len(cols), E(gname), E(gdesc)))
            out.extend(rows)

    # the summary per group, weighted by importance
    srows = []
    for gname, gdesc, tests in GROUPS:
        if not any(t[0] in vals[0] for t in tests):
            continue                    # a group vslop's file has no rows of (older result files: Disk)
        cells = []
        for i in range(1, len(cols)):
            if vals[i] is None:
                cells.append('<td class="num dim">&ndash;</td>')
                continue
            sw = sl = 0.0
            n = [0, 0, 0]
            for name, _, imp, _ in tests:
                a = adv_of(i, name)
                if not a:
                    continue
                t, _ = tone(a)
                n[0 if t > 0 else 1 if t == 0 else 2] += 1
                sw += imp
                sl += imp * math.log(max(1 / CLAMP, min(CLAMP, a)))
            if not sw:
                cells.append('<td class="num dim">n/a</td>')
                continue
            g = math.exp(sl / sw)
            cells.append('<td class="num">%s<span class="sub">%d better, %d even, %d worse</span></td>'
                         % (arrow(g, nid(), 26, cols[i][0])[0], n[0], n[1], n[2]))
        srows.append('<tr><td><strong>%s</strong><span class="sub">%s</span></td>%s</tr>' % (E(gname), E(gdesc), "".join(cells)))

    # what you feel
    frows = []
    for name in FELT:
        if name not in vals[0]:
            continue
        desc, imp, tip = info[name]
        unit = vals[0][name][2]
        cells = []
        for i in range(len(cols)):
            if vals[i] is None:
                cells.append('<td class="num dim">&ndash;</td>')
                continue
            v = vals[i].get(name, (None,))[0]
            if v is None:
                cells.append('<td class="num dim">n/a</td>')
                continue
            a = adv_of(i, name) if i else None
            cells.append('<td class="num">%s%s</td>' % (human(v, unit), arrow(a, nid(), who=cols[i][0])[0] if a else ""))
        frows.append('<tr><td class="t" tabindex="0" data-tip="%s">%s</td>%s</tr>'
                     % (E(tip), E(desc[0].upper() + desc[1:]), "".join(cells)))

    head = "".join('<th class="num">%s%s</th>' % (E(l), '<span class="sub">%s</span>' % E(n) if n else "")
                   for l, _, n in cols)
    shead = "".join('<th class="num">%s<span class="sub">against vslop</span></th>' % E(l) for l, _, _ in cols[1:])
    env = cols[0][1][0]
    page = TEMPLATE.format(
        title=E(meta.get("title", "")), about=meta.get("about", ""), cpu=E(env.get("cpu", "?")),
        cpus=E(env.get("cpus", "?")), mem=E(meta.get("memory", "2 GB")), boot=E(env.get("boot", "?").upper()),
        head=head, rows="\n        ".join(out), shead=shead, srows="\n        ".join(srows),
        frows="\n        ".join(frows),
        demo="".join(arrow(r, "d%d" % i, who="example")[0] for i, r in enumerate((0.25, 0.6, 1.0, 1.7, 4.0))),
        dots="".join('<span>%s %s</span>' % (dots(k), IMP[k]) for k in (3, 2, 1)))
    sys.stdout.write(page)


TEMPLATE = """<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Benchmark: vslop against other VMs - VirtualSlop</title>
<meta name="description" content="vslbench64 results: vslop against QEMU, VMware Workstation and VirtualBox on one Windows host with the hypervisor on.">
<link rel="icon" type="image/png" href="assets/favicon.png">
<script>(function(){{try{{var q=/[?&]theme=(dark|light)/.exec(location.search);var t=q?q[1]:localStorage.getItem("vslop-theme");if(t==="dark"||t==="light")document.documentElement.setAttribute("data-theme",t);}}catch(e){{}}}})();</script>
<link rel="stylesheet" href="assets/style.css">
<style>
.bench td, .bench th {{ vertical-align: middle; }}
.bench td {{ padding-top: 0.35rem; padding-bottom: 0.35rem; }}
.bench td:nth-child(2) {{ white-space: nowrap; }}
.bench th .sub {{ display: block; font-family: var(--sans); text-transform: none; letter-spacing: 0; font-weight: 400; }}
.bench tr.grp th {{ background: var(--code-bg); font-weight: 600; text-align: left; padding-top: 0.7rem; }}
.bench tr.grp th .dim {{ font-weight: 400; font-size: 0.88rem; }}
.cmp {{ display: inline-flex; align-items: center; gap: 0.2rem; margin-left: 0.5rem; vertical-align: middle; }}
.cmp .r {{ font-size: 0.78rem; font-weight: 600; min-width: 3.2rem; text-align: left; }}
.arw {{ flex: none; }}
.legend {{ display: flex; flex-wrap: wrap; gap: 1.2rem; align-items: center; margin: 0.6rem 0 0.4rem; }}
.imp {{ font-size: 0.6rem; letter-spacing: 0.05em; color: var(--accent); margin-right: 0.3rem; vertical-align: middle; }}
.imp .off {{ color: var(--line-strong); }}
td.t {{ cursor: help; }}
td.t:focus {{ outline: 2px solid var(--accent); outline-offset: -2px; }}
#tip {{ position: fixed; z-index: 50; max-width: 24rem; padding: 0.55rem 0.75rem; border-radius: 6px;
  background: var(--surface); color: var(--text); border: 1px solid var(--line-strong);
  box-shadow: 0 6px 24px rgba(0,0,0,0.18); font-size: 0.86rem; line-height: 1.45; pointer-events: none; }}
#tip[hidden] {{ display: none; }}
</style>
</head>
<body>
<a class="skip" href="#main">Skip to content</a>

<header class="site-head">
  <div class="shell">
    <a class="brand" href="index.html"><b>VirtualSlop</b><span>vslop</span></a>
    <nav class="site-nav" aria-label="Site">
      <a href="index.html">Overview</a>
      <a href="index.html#features">Features</a>
      <a href="roadmap.html#roadmap">Roadmap</a>
      <a href="guide.html">Guide</a>
      <a href="how-it-works.html">How it works</a>
      <a href="compare.html" aria-current="page">Compare</a>
      <a href="security.html">Security lessons</a>
      <a href="audit.html">Audit</a>
      <a href="https://github.com/c0nfund0/VirtualSlop">GitHub</a>
      <button class="theme-btn" id="theme-btn" type="button" hidden>dark</button>
    </nav>
  </div>
</header>

<main id="main" class="shell">
  <div class="pagehead">
    <p class="eyebrow">Compare &middot; benchmark</p>
    <h1>vslop against other VMs: vslbench64</h1>
    <p class="lede">{title}</p>
  </div>
  <p class="prose">One Windows host with the Windows hypervisor on: {cpu}. Each VM had {cpus} CPUs and {mem}
    of RAM and booted <code>vslbench64</code>, vslop's 64-bit benchmark OS, through {boot}. {about}</p>

  <div class="legend small" aria-hidden="true">{demo}</div>
  <p class="small dim">vslop is the yardstick. The arrow next to another VM's value says how that VM compares with
    vslop: up and green where it is better than vslop, down and red where it is worse, flat and grey within 5%; the
    steeper and the stronger the colour, the larger the difference, fully at 4&times;. The number is the ratio. Point
    at a test, or tab to it, for what it affects; point at an arrow for what it says.</p>
  <div class="legend small">{dots}</div>

  <h2 id="feel">What you feel: waking up and timers</h2>
  <p class="prose">A desktop guest is idle almost all the time: its CPUs sit halted until something happens. Every key
    press, mouse move, screen refresh and finished disk read first has to wake a halted CPU, and every animation,
    video frame and sound buffer waits for a timer. These delays are paid on every reaction, so a few milliseconds
    here make a VM feel sluggish even when it wins most other rows. Port and MMIO accesses cost each VM well under
    10&nbsp;&micro;s: thousands of them add CPU time, but no single one is long enough to see.</p>
  <div class="tablewrap bench"><table>
    <thead><tr><th>Delay</th>{head}</tr></thead>
    <tbody>
        {frows}
    </tbody>
  </table></div>

  <h2 id="summary">By group</h2>
  <p class="small dim">Each arrow sums up how one VM compares with vslop in one group: the ratios of its tests averaged (geometrically), the tests
    weighted by importance (&#9679;&#9679;&#9679; three times &#9679;), one test counting at most 10&times;.</p>
  <div class="tablewrap bench"><table>
    <thead><tr><th>Group</th>{shead}</tr></thead>
    <tbody>
        {srows}
    </tbody>
  </table></div>

  <h2 id="all">Every test</h2>
  <div class="tablewrap bench"><table>
    <thead><tr><th>Test</th><th>Unit</th>{head}</tr></thead>
    <tbody>
        {rows}
    </tbody>
  </table></div>

  <p class="small dim">One run of each; differences of a few percent are noise. The results files and the
    script that made this page: <code>bench/results/</code> and <code>bench/page64.py</code>; how to run the
    benchmark yourself: <code>bench/README.md</code>. The feature comparison is on
    <a href="compare.html">Compare</a>.</p>
</main>
<div id="tip" role="tooltip" hidden></div>

<footer class="site-foot">
  <div class="shell">
    <p>VirtualSlop / <span class="mono">vslop</span>. Source: <a href="https://github.com/c0nfund0/VirtualSlop">c0nfund0/VirtualSlop</a>.</p>
    <p>Developed by AI (Claude, an Anthropic model) under the owner's direction. GPL-3.0-or-later.
      Static page: no trackers, no external resources.</p>
  </div>
</footer>

<script>
(function () {{
  var tip = document.getElementById("tip"), cur = null;
  function show(el) {{
    cur = el; tip.textContent = el.getAttribute("data-tip"); tip.hidden = false;
    var r = el.getBoundingClientRect(), w = tip.offsetWidth, h = tip.offsetHeight;
    var x = Math.min(Math.max(8, r.left), window.innerWidth - w - 8);
    var y = r.bottom + 6; if (y + h > window.innerHeight - 8) y = r.top - h - 6;
    tip.style.left = x + "px"; tip.style.top = Math.max(8, y) + "px";
  }}
  function hide() {{ cur = null; tip.hidden = true; }}
  function find(e) {{ return e.target.closest ? e.target.closest("[data-tip]") : null; }}
  document.addEventListener("mouseover", function (e) {{ var el = find(e); if (el && el !== cur) show(el); else if (!el && cur) hide(); }});
  document.addEventListener("focusin", function (e) {{ var el = find(e); if (el) show(el); }});
  document.addEventListener("focusout", hide);
  document.addEventListener("keydown", function (e) {{ if (e.key === "Escape") hide(); }});
  window.addEventListener("scroll", hide, {{ passive: true }});
}})();
</script>
<script src="status.js"></script>
<script src="assets/site.js"></script>
</body>
</html>
"""

if __name__ == "__main__":
    main()
