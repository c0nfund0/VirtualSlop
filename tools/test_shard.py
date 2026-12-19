#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run one share of `make test` (the Makefile's `test` recipe), for CI jobs
that split the suite between them, and time every test.

    tools/test_shard.py K N [--tests FILE] [--weights FILE] [--times FILE]
    tools/test_shard.py --shares-needed N [--tests FILE] [--weights FILE]

Runs the suite commands that fall to share K of N (0 <= K < N). The shares
are balanced by weight: each command's seconds from FILE (lines "SECONDS
COMMAND", as --times writes them), else a guess from its name; commands
are dealt out heaviest first to the lightest share, so every job gets the
same split for the same inputs. Unlike `make test` it does not stop at the
first failure: every test of the share runs, and the failures are listed
at the end (exit 1). --times FILE appends "SECONDS COMMAND" for each test
run, and a table of the slowest goes to stdout.

N = 1 runs the whole suite in order (with timings).

--tests FILE takes the commands from FILE (one a line; blank lines and
# comments ignored) instead of the whole suite: CI's pull requests give it
the selection of `tools/test_changed.py --ci-plan`. --shares-needed N
prints how many of N shares are worth starting for those commands (a
share is a CI job that spends minutes on its set-up first): one per
SHARE_SECONDS of tests, at least 1, at most N; 0 for no commands.
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_changed  # noqa: E402  (suite(), run_one())


SHARE_SECONDS = 900


def guess(cmd):
    """Seconds a test takes on a CI runner, roughly, when no timing is known."""
    s = test_changed.script_of(cmd) or cmd
    if "test_iso_boot" in s:
        return 180
    if s.endswith("test_net.sh"):
        return 120
    if s.endswith("_linux.sh") or "snapshot_linux" in s:
        return 120
    for heavy in ("test_manager", "test_vmwin", "test_import", "test_close", "test_vmlib", "test_record",
                  "test_uefi_flash", "test_fuzz_repro", "test_control_net", "test_usb", "test_tpm",
                  "test_gdb", "test_virtiofs", "test_net_thread"):
        if heavy in s:
            return 60
    return 15


# Tests that use what another test of the suite left in build/: the share of
# the first gets the second too, right after it (the scripts' "needs ...
# from tests/X" SKIP lines). test_linux_boot.sh runs before the suite in
# every CI job, so it is not here.
AFTER = {
    "test_virtio_gpu_resize_linux.sh": "test_virtio_gpu_linux.sh",
}


def weights(path):
    w = {}
    if path and os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                sec, _, cmd = line.strip().partition(" ")
                try:
                    w[cmd] = float(sec)
                except ValueError:
                    pass
    return w


def split(cmds, n, known):
    """[[cmd...] per share]; heaviest first into the lightest share, each
    share then in the suite's own order."""
    order = {c: i for i, c in enumerate(cmds)}
    base = {os.path.basename(test_changed.script_of(c) or c): c for c in cmds}
    follow = {}   # first command -> [commands that need it]
    for later, first in AFTER.items():
        if later in base and first in base:
            follow.setdefault(base[first], []).append(base[later])
    tied = {c for cs in follow.values() for c in cs}

    def w(c):
        return known.get(c, guess(c)) + sum(known.get(x, guess(x)) for x in follow.get(c, []))
    load, shares = [0.0] * n, [[] for _ in range(n)]
    for c in sorted((c for c in cmds if c not in tied), key=lambda c: (-w(c), order[c])):
        k = min(range(n), key=lambda i: (load[i], i))
        shares[k] += [c] + follow.get(c, [])
        load[k] += w(c)
    return [sorted(s, key=order.get) for s in shares], load


def read_tests(path):
    with open(path, encoding="utf-8") as f:
        return [l.strip() for l in f if l.strip() and not l.lstrip().startswith("#")]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("k", type=int, nargs="?")
    ap.add_argument("n", type=int, nargs="?")
    ap.add_argument("--tests", help="the commands to share out, one a line (default: all of make test)")
    ap.add_argument("--shares-needed", type=int, metavar="N",
                    help="only print how many of N shares the commands need")
    ap.add_argument("--weights", help="seconds per command, from an earlier --times")
    ap.add_argument("--times", help="append each test's seconds here")
    ap.add_argument("--list", action="store_true", help="only print the share's commands")
    a = ap.parse_args()
    cmds = read_tests(a.tests) if a.tests else test_changed.suite()
    if a.shares_needed is not None:
        if a.shares_needed < 1:
            ap.error("--shares-needed needs N >= 1")
        known = weights(a.weights)
        total = sum(known.get(c, guess(c)) for c in cmds)
        print(0 if not cmds else max(1, min(a.shares_needed, -(-int(total) // SHARE_SECONDS))))
        return
    if a.k is None or a.n is None or a.n < 1 or not 0 <= a.k < a.n:
        ap.error("need 0 <= K < N")
    if not cmds and not a.tests:
        sys.exit("test_shard: no `test` recipe in the Makefile")
    shares, load = split(cmds, a.n, weights(a.weights))
    mine = shares[a.k]
    if a.list:
        print("# share %d of %d: %d of %d tests, about %.0f s" % (a.k, a.n, len(mine), len(cmds), load[a.k]))
        print("\n".join(mine))
        return
    if not mine:
        print("test_shard: nothing for share %d of %d" % (a.k, a.n))
        return
    failed, took = [], []
    for c in mine:
        t0 = time.monotonic()
        ok, _ = test_changed.run_one(c)
        dt = time.monotonic() - t0
        took.append((dt, c))
        if a.times:
            with open(a.times, "a", encoding="utf-8") as f:
                f.write("%.1f %s\n" % (dt, c))
        if not ok:
            failed.append(c)
            print("FAILED: %s" % c, flush=True)
    print("\n=== share %d of %d: %d tests, %.0f s; slowest:" % (a.k, a.n, len(mine), sum(t for t, _ in took)))
    for dt, c in sorted(took, reverse=True)[:10]:
        print("%7.1f s  %s" % (dt, c))
    if failed:
        print("\n%d failed:\n  %s" % (len(failed), "\n  ".join(failed)))
        sys.exit(1)


if __name__ == "__main__":
    main()
