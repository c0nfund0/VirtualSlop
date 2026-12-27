#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""compare64.py - compare vslbench64 results: VM against VM against host.

  python3 compare64.py [--markdown] [--label NAME ...] FILE [FILE ...]

Each FILE is a serial log of the benchmark OS (vslop's COM1 output,
VirtualBox's "Raw File", QEMU's -serial file:) or vslbench-host's output;
the last complete "VSLBENCH64 v1 begin ... end" block in it is used, and
anything else in the file is ignored. The first file is the baseline: every
other column shows its value and the ratio to the baseline, oriented so that
above 1 is better (for rates - units ending in "/s", and IOPS - the ratio
of values; for times - "ns", "us" - and the rest the inverse). The net_* rows of vslbench-host are its loopback baseline (UDP over
127.0.0.1); a VM's go through its NAT to `vslbench-host -net-server`.

Standard library only. The files are data: nothing in them is run, and
only printable characters are printed.
"""
import argparse
import os
import re
import sys

LINE = re.compile(r"VSLBENCH64 v1 (begin|end|env|result)\b ?(.*)")
ANSI = re.compile(r"\x1b\[[0-9;=?]*[A-Za-z]")
MAX_BYTES = 64 << 20


def clean(s, n=200):
    s = ANSI.sub("", s)
    return "".join(c for c in s if c.isprintable())[:n]


def parse(path):
    """(env dict, [(name, unit, value or None, text)]) of the last full block"""
    with open(path, "rb") as f:
        data = f.read(MAX_BYTES)
    best, cur = None, None
    for raw in data.decode("utf-8", "replace").splitlines():
        m = LINE.search(clean(raw, 1000))
        if not m:
            continue
        kind, rest = m.group(1), m.group(2).strip()
        if kind == "begin":
            cur = ({}, [])
        elif cur is None:
            continue
        elif kind == "end":
            best, cur = cur, None
        elif kind == "env":
            k, _, v = rest.partition(" ")
            if k and len(cur[0]) < 100:
                cur[0][clean(k, 40)] = clean(v, 120)
        elif kind == "result":
            p = rest.split(" ", 3)
            if len(p) < 3 or len(cur[1]) >= 500:
                continue
            name, unit, val = clean(p[0], 40), clean(p[1], 16), p[2]
            try:
                num = float(val)
                if num != num or abs(num) > 1e18:
                    raise ValueError
                cur[1].append((name, unit, num, val))
            except ValueError:
                note = clean(" ".join(p[2:]), 40)
                cur[1].append((name, unit, None, note))
    if best is None:
        sys.exit("compare64.py: %s: no complete VSLBENCH64 v1 block" % clean(path))
    return best


def higher(unit):
    """True for a unit where more is better: a rate (MB/s, pkt/s, ...) or IOPS"""
    return unit.endswith("/s") or unit == "IOPS"


def ratio(unit, base, v):
    if base is None or v is None or base <= 0 or v <= 0:
        return None
    return v / base if higher(unit) else base / v


def fmt(v):
    if v is None:
        return "-"
    a = abs(v)
    return "%.0f" % v if a >= 1000 else "%.1f" % v if a >= 100 else "%.2f" % v if a >= 10 else "%.3f" % v


def main():
    ap = argparse.ArgumentParser(description="Compare vslbench64 results (the first file is the baseline).")
    ap.add_argument("files", nargs="+")
    ap.add_argument("--label", action="append", default=[], help="column name, one per file in order")
    ap.add_argument("--markdown", action="store_true", help="a Markdown table")
    a = ap.parse_args()
    runs = [parse(f) for f in a.files]
    labels = []
    for i, f in enumerate(a.files):
        if i < len(a.label):
            labels.append(clean(a.label[i], 30))
        else:
            labels.append(clean(os.path.splitext(os.path.basename(f))[0], 30))
    order, units = [], {}
    for env, res in runs:
        for name, unit, _, _ in res:
            if name not in units:
                order.append(name)
                units[name] = unit
    vals = [{n: (v, t) for n, _, v, t in res} for _, res in runs]
    header = ["test", "unit"] + labels
    rows = []
    for name in order:
        unit = units[name]
        base = vals[0].get(name, (None, "missing"))[0]
        row = [name, unit]
        for i, vv in enumerate(vals):
            v, t = vv.get(name, (None, "missing"))
            cell = fmt(v) if v is not None else t.split(" ")[0]
            if i:
                r = ratio(unit, base, v)
                if r is not None:
                    cell += " x%.2f" % r
            row.append(cell)
        rows.append(row)
    info = []
    for lab, (env, _) in zip(labels, runs):
        keys = ("boot", "cpus", "hv_vendor", "tsc_mhz", "clock_check", "cpu", "net_nic", "net_server",
                "disk_ctrl", "disk_cache")
        info.append("%s: %s" % (lab, ", ".join("%s=%s" % (k, env[k]) for k in keys if k in env)))
    if a.markdown:
        print("| " + " | ".join(header) + " |")
        print("|" + "---|" * len(header))
        for r in rows:
            print("| " + " | ".join(r) + " |")
        print()
        for s in info:
            print("- " + s)
    else:
        w = [max(len(h), *(len(r[i]) for r in rows)) for i, h in enumerate(header)]
        print("  ".join(h.ljust(w[i]) for i, h in enumerate(header)))
        for r in rows:
            print("  ".join(c.ljust(w[i]) if i < 2 else c.rjust(w[i]) for i, c in enumerate(r)))
        print()
        for s in info:
            print(s)
        print("xN: the ratio to %s, above 1 = better (faster)" % labels[0])


if __name__ == "__main__":
    main()
