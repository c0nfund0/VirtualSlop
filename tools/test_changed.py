#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run only the tests that cover what changed (`make test-changed`).

The full `make test` is for pushes (docs/CODING.md 7.4); while developing,
this picks the checks that cover the files changed since a base and runs
them after `make`.

What changed: files that differ between the base and the working tree
(committed, staged, unstaged, deleted) plus untracked files. The base is
the merge-base of HEAD with origin/bootstrap; --base REF (make BASE=REF)
takes the merge-base with REF instead. --files A B ... gives the list
directly (the selector's own test, tests/test_select.sh, uses that).

Which tests: the suite is the Makefile's `test` recipe, read each run, so
a test added there is known here. Each test's coverage is read from its
own files, not kept in a list here:
  - its own files: the script, and the tests/ files it names (the test
    .c/.py it builds or runs, helpers such as tests/make_initrd.py), and
    what those #include from tests/ (tests/control_stub.h ...);
  - the src/ files named in any of them (comments count: "the AHCI
    controller (src/dev/dev_ahci.c)" is how scripts say what they test),
    `srcs_except` arguments, and #includes of src/ headers. A module is
    its .c and .h together: naming dev_ahci.c covers dev_ahci.h;
  - `$HOST_POSIX`/`$HOST_FS_POSIX`/`$HOST_WIN`/`$HOST_FS_WIN` from
    tests/srcs.sh cover those host files; $MACHINE_SRCS and $CTL_SRCS do
    NOT count (nearly every unit test links them; `make` catches compile
    errors, the escalations below the rest);
  - a test that runs build/vslop (a guest test) covers src/vslop_kvm.c
    and src/host/host_posix.c;
  - `# covers: PATTERN ...` lines in the script add files by pattern
    (fnmatch: `*` also crosses folders), for guest tests whose subject is
    not named by path. `# covers-all: PATTERN` is for checks that read
    every file (test_guest_mem.sh): they run for a match but do not count
    as its test. `# covers-only: PATTERN` replaces everything read from
    the script (for one that names files as data: tests/test_select.sh).
Fuzz reproducers (tests/test_fuzz_repro.sh TARGET...): a target covers
what its harness tests/fuzz/fuzz_TARGET.c names and includes, plus the
`# fuzz-covers TARGET: PATTERN ...` lines in tests/test_fuzz_repro.sh
(the targets that share tests/fuzz/fuzz_vslop.c). Changing a harness,
reproducer (tests/fuzz/repro/TARGET-*) or seed (corpus/TARGET/) runs it.
A change to tests/test_fuzz_repro.sh or tests/fuzz/build.sh that only adds
targets (their names in ALL, their case lines or alternatives, their
fuzz-covers lines) runs those targets; any other change to them runs
every target. The base version is the merge-base's (git show), or the
file given by --old PATH=FILE.

Escalation:
  FULL   (the whole `make test`): FULL_PATTERNS below - the files every
         module and test is built on.
  BROAD  (the SMOKE set + whatever the data selects): BROAD_PATTERNS.
  docs   (*.md, docs/, licences, .github/): nothing; there is no docs check
         (a .github/ file a test's `# covers:` names runs that test: the
         workflows, linted by tests/test_release_tool.sh).
  a src/ file no test names: SMOKE, and it says so.
  anything else no test names: nothing, listed as uncovered.

Tests kept out of `make test` (tests/test_*.sh not in its recipe:
test_net.sh, test_iso_boot.sh, test_virtiofs_linux.sh) are listed when
they cover a change; --extra (make EXTRA=1) runs them too.

--ci-plan (CI's pull requests, .github/workflows/linux-tests.yml and
fuzz.yml; docs/CI_RUNNER.md) prints the plan as JSON instead of running:
  mode     "full" when the selection is the whole suite, or a file in
           CI_FULL_PATTERNS changed (the CI workflow, the selector and
           the sharder themselves); else "selected"
  tests    the commands to run (selected: the selection plus the covering
           tests kept out of make test; test_net.sh with both cards)
  windows  the tests whose Windows programs CI's windows-native job runs
  fuzz     the libFuzzer targets of tests/fuzz/build.sh to run (all for
           "full", for a changed harness script or fuzz.yml; only the new
           ones when build.sh just gained targets)
"""
import argparse
import fnmatch
import os
import re
import signal
import subprocess
import sys
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# The files everything is built on: any change runs the whole suite.
FULL_PATTERNS = [
    "src/core/base.*", "src/core/guest_mem.*", "src/core/bus.*",
    "src/core/machine.*", "src/core/vslop_core.h", "src/plat.h",
    "Makefile", "tests/srcs.sh",
]
# Shared by many tests or by every guest: the smoke set plus the data.
BROAD_PATTERNS = [
    "src/vslop.c", "src/vslop_kvm.c", "src/host/*", "tests/control_stub.h",
    "tests/stub_host_disk.h", "build.bat",
]
# Build, a guest boot or two, and the unit tests that walk the whole
# machine model (every device's snapshot section, the control port).
SMOKE = [
    "./tests/test_guest_mem.sh", "./tests/test_bootdemo.sh",
    "./tests/test_linux_boot.sh", "./tests/test_control.sh",
    "./tests/test_snapshot.sh",
]
DOC_PATTERNS = ["*.md", "docs/*", "LICENSE*", "COPYING*", ".github/*", ".gitignore"]
FUZZ_SCRIPT = "./tests/test_fuzz_repro.sh"
# --ci-plan: files whose change runs CI's whole suite (they decide what CI
# runs), files whose change runs every libFuzzer target, and the tests that
# build the programs CI's windows-native job runs on a real Windows.
CI_FULL_PATTERNS = [".github/workflows/linux-tests.yml", "tools/test_changed.py", "tools/test_shard.py"]
CI_FUZZ_ALL = [".github/workflows/fuzz.yml", "tests/fuzz/build.sh", "tests/fuzz/standalone_main.c"]
WINDOWS_NATIVE = ["test_config", "test_virtiofs", "test_tpm", "test_attach", "test_close", "test_manager"]
GUEST_FILES = ["src/vslop_kvm.c", "src/host/host_posix.c", "src/host/sandbox_posix.c"]
HOST_VARS = {
    "HOST_POSIX": ["src/host/host_posix.c", "src/host/sandbox_posix.c", "src/host/host_fs_posix.c"],
    "HOST_FS_POSIX": ["src/host/host_fs_posix.c"],
    "HOST_WIN": ["src/host/host_win.c", "src/host/host_fs_win.c"],
    "HOST_FS_WIN": ["src/host/host_fs_win.c"],
}
MENTION = re.compile(r"(?<![\w./-])((?:src|tests|tools|bench)/[\w./-]*\w)")
INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)
COVERS = re.compile(r"^#\s*covers:\s*(.+)$", re.M)
COVERS_ONLY = re.compile(r"^#\s*covers-only:\s*(.+)$", re.M)
COVERS_ALL = re.compile(r"^#\s*covers-all:\s*(.+)$", re.M)
FUZZ_COVERS = re.compile(r"^#\s*fuzz-covers\s+(\w+):\s*(.+)$", re.M)


def read(path):
    try:
        with open(os.path.join(ROOT, path), encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


# The base version of a changed file, for the fuzz scripts (fuzz_added()):
# --old PATH=FILE, else `git show MERGE-BASE:PATH`; None = unknown.
OLD_FILES = {}
BASE_REF = None


def old_text(path):
    if path in OLD_FILES:
        try:
            with open(OLD_FILES[path], encoding="utf-8", errors="replace") as f:
                return f.read()
        except OSError:
            return None
    try:
        mb = subprocess.run(["git", "merge-base", "HEAD", BASE_REF or "origin/bootstrap"], cwd=ROOT, check=True,
                            capture_output=True, text=True).stdout.strip()
        return subprocess.run(["git", "show", "%s:%s" % (mb, path)], cwd=ROOT, check=True,
                              capture_output=True, text=True, errors="replace").stdout
    except (subprocess.CalledProcessError, OSError):
        return None


FUZZ_ALL_LINE = re.compile(r'^ALL="([^"]*)"', re.M)
CASE_LINE = re.compile(r"^(\s*)([a-z0-9_]+(?:\|[a-z0-9_]+)*)\)(.*)$")


def fuzz_added(path):
    """The targets a change to a fuzz script (test_fuzz_repro.sh, build.sh)
    only adds: a set, or None when it changes anything else (its shared
    parts, or a target that was there) - then every target runs."""
    new, old = read(path), old_text(path)
    if old is None:
        return None
    mn, mo = FUZZ_ALL_LINE.search(new), FUZZ_ALL_LINE.search(old)
    if not mn or not mo:
        return None
    added = set(mn.group(1).split()) - set(mo.group(1).split())
    if not added or set(mo.group(1).split()) - set(mn.group(1).split()):
        return None
    # the new text with the added targets taken out must be the old text
    out, skip = [], False
    for line in new.split("\n"):
        if skip:                                   # the rest of a dropped case entry
            skip = not line.rstrip().endswith(";;")
            continue
        m = FUZZ_COVERS.match(line)
        if m and m.group(1) in added:
            continue
        line = FUZZ_ALL_LINE.sub(lambda a: 'ALL="%s"' % " ".join(w for w in a.group(1).split() if w not in added), line)
        m = CASE_LINE.match(line)
        if m and not line.lstrip().startswith("#"):
            alts = m.group(2).split("|")
            keep = [a for a in alts if a not in added]
            if not keep:
                skip = not line.rstrip().endswith(";;")
                continue
            if len(keep) != len(alts):
                line = "%s%s)%s" % (m.group(1), "|".join(keep), m.group(3))
        out.append(line)
    return added if "\n".join(out) == old else None


def exists(path):
    return os.path.isfile(os.path.join(ROOT, path))


def unit(path):
    """A module is its .c and .h together."""
    if path.startswith("src/") and path.endswith((".c", ".h")):
        return path[:-2]
    return path


def matches(path, patterns):
    return any(fnmatch.fnmatch(path, p) for p in patterns)


def suite():
    """The commands of the Makefile's `test` recipe, in order."""
    cmds, inside = [], False
    for line in read("Makefile").splitlines():
        if re.match(r"^test\s*:", line):
            inside = True
            continue
        if inside:
            if line.startswith("\t"):
                cmds.append(line.strip())
            else:
                break
    return cmds


def script_of(cmd):
    """The file a suite command runs: ./tests/x.sh, python3 tests/x.py ..."""
    for word in cmd.split():
        w = word[2:] if word.startswith("./") else word
        if w.startswith(("tests/", "tools/")) and exists(w):
            return w
    return None


class Test:
    def __init__(self, cmd, script):
        self.cmd, self.script = cmd, script
        self.own = set()       # files that are the test itself
        self.units = set()     # modules it covers
        self.patterns = []     # `# covers:` patterns
        self.patterns_all = [] # `# covers-all:` (checks over every file)
        self.guest = False
        self._scan()

    def _add_own(self, path, todo):
        if path not in self.own:
            self.own.add(path)
            todo.append(path)

    def _scan(self):
        todo = []
        self._add_own(self.script, todo)
        while todo:
            path = todo.pop()
            text = read(path)
            here = os.path.dirname(path)
            # Paths are read from the script and its own test_* files only:
            # shared helpers (tests/control_stub.h, make_initrd.py) name
            # half the machine and other tests; from them only #includes
            # of tests/ files are followed.
            mine = path == self.script or (os.path.basename(path).startswith("test_")
                                           and not path.endswith(".sh"))
            for m in MENTION.findall(text) if mine else ():
                m = m.rstrip(".")
                if m.startswith(("src/", "tools/")):
                    self.units.add(unit(m))
            # tests/ files it runs or builds: named outside comments and
            # messages, and tests/test_NAME.c/.py beside tests/test_NAME.sh
            # (some are built through the Makefile: make build/test_tpm)
            if path == self.script:
                for ext in (".c", ".py"):
                    if exists(path[:-3] + ext):
                        self._add_own(path[:-3] + ext, todo)
            if mine and path.endswith((".sh", ".py")):
                code = "\n".join(l for l in text.splitlines()
                                 if not l.lstrip().startswith(("#", "echo", "print")))
                for m in MENTION.findall(code):
                    m = m.rstrip(".")
                    if m.startswith(("tests/", "bench/")) and exists(m) and m != "tests/srcs.sh":
                        self._add_own(m, todo)
            if path.endswith((".c", ".h", ".S")):
                for inc in INCLUDE.findall(text):
                    local = os.path.normpath(os.path.join(here, inc))
                    if exists(local) and local.startswith("tests/"):
                        self._add_own(local, todo)
                    elif not mine:
                        continue
                    elif exists(local) and local.startswith("src/"):
                        self.units.add(unit(local))
                    elif exists("src/" + inc):
                        self.units.add(unit("src/" + inc))
            if path == self.script:
                for var, files in HOST_VARS.items():
                    if re.search(r"\$\{?%s\b" % var, text):
                        self.units.update(unit(f) for f in files)
                if re.search(r"build/vslop(?![-.\w])", text):
                    self.guest = True
                for line in COVERS.findall(text):
                    self.patterns += line.split()
                for line in COVERS_ALL.findall(text):
                    self.patterns_all += line.split()
        if self.guest:
            self.units.update(unit(f) for f in GUEST_FILES)
        only = COVERS_ONLY.findall(read(self.script))
        if only:   # a script that names files as data (tests/test_select.sh)
            self.own, self.units, self.guest = {self.script}, set(), False
            self.patterns = " ".join(only).split()

    def covers(self, path):
        return path in self.own or unit(path) in self.units or matches(path, self.patterns)

    def checks(self, path):
        """A check that reads every file (`# covers-all:`): it runs, but
        does not count as a test of the file."""
        return matches(path, self.patterns_all)


class Fuzz:
    """tests/test_fuzz_repro.sh's targets and what each covers."""
    def __init__(self):
        text = read("tests/test_fuzz_repro.sh")
        m = re.search(r'^ALL="([^"]*)"', text, re.M)
        self.targets = m.group(1).split() if m else []
        self.units = {t: set() for t in self.targets}
        self.patterns = {t: [] for t in self.targets}
        self.harness = {}
        for t, pats in FUZZ_COVERS.findall(text):
            if t in self.patterns:
                self.patterns[t] += pats.split()
        for t in self.targets:
            own = "tests/fuzz/fuzz_%s.c" % t
            h = own if exists(own) else "tests/fuzz/fuzz_vslop.c"
            self.harness[t] = h
            src = read(h)
            for mm in MENTION.findall(src):
                if mm.startswith("src/"):
                    self.units[t].add(unit(mm.rstrip(".")))
            for inc in INCLUDE.findall(src):
                if exists("src/" + inc):
                    self.units[t].add(unit("src/" + inc))
        # the harness for the shared targets names the whole machine; those
        # targets go by their fuzz-covers lines
        for t in self.targets:
            if self.harness[t] == "tests/fuzz/fuzz_vslop.c":
                self.units[t] = set()

    def select(self, path):
        """(targets, all?) for one changed file."""
        if path == "tests/test_fuzz_repro.sh":
            added = fuzz_added(path)
            if added and added <= set(self.targets):
                return added, False
        if path in ("tests/test_fuzz_repro.sh", "tests/fuzz/standalone_main.c"):
            return set(self.targets), True
        m = re.match(r"tests/fuzz/(?:repro/([a-z0-9_]+)-|corpus/([a-z0-9_]+)/)", path)
        if m:
            t = m.group(1) or m.group(2)
            return ({t} if t in self.targets else set(self.targets)), False
        hit = {t for t in self.targets if self.harness[t] == path}
        hit |= {t for t in self.targets
                if unit(path) in self.units[t] or matches(path, self.patterns[t])}
        return hit, False


def changed_files(base):
    def git(*args):
        return subprocess.run(("git",) + args, cwd=ROOT, check=True,
                               capture_output=True, text=True).stdout
    ref = base or "origin/bootstrap"
    try:
        mb = git("merge-base", "HEAD", ref).strip()
    except subprocess.CalledProcessError:
        sys.exit("test-changed: no merge-base of HEAD and %s (git fetch origin, or BASE=REF)" % ref)
    files = set(git("diff", "--name-only", mb).split("\n"))
    files |= set(git("ls-files", "--others", "--exclude-standard").split("\n"))
    files.discard("")
    return mb, sorted(files)


def select(files):
    cmds = suite()
    tests = []
    for c in cmds:
        s = script_of(c)
        if s and c != FUZZ_SCRIPT:
            tests.append(Test(c, s))
    in_suite = {t.script for t in tests} | {"tests/test_fuzz_repro.sh"}
    extras = [Test("./" + s, s) for s in sorted(
        "tests/" + f for f in os.listdir(os.path.join(ROOT, "tests"))
        if f.startswith("test_") and f.endswith(".sh")) if s not in in_suite]
    fuzz = Fuzz()

    picked = {}        # command -> reasons
    extra = {}
    fuzz_t, fuzz_all = set(), False
    full = False
    docs, uncovered = [], []

    def pick(where, cmd, why):
        where.setdefault(cmd, [])
        if why not in where[cmd]:
            where[cmd].append(why)

    for f in files:
        # docs run nothing; a .github/ file a test names by `# covers:` (the
        # workflows: actionlint in test_release_tool.sh) runs that test
        if matches(f, DOC_PATTERNS) and not (f.startswith(".github/") and any(t.covers(f) for t in tests)):
            docs.append(f)
            continue
        if matches(f, FULL_PATTERNS):
            full = True
            for c in cmds:
                pick(picked, c, f + " (shared by everything: full suite)")
            continue
        hit = False
        for t in tests:
            if t.covers(f):
                pick(picked, t.cmd, f)
                hit = True
            elif t.checks(f):
                pick(picked, t.cmd, f)
        for t in extras:
            if t.covers(f):
                pick(extra, t.cmd, f)
                hit = True
        ft, fa = fuzz.select(f)
        if ft:
            hit = True
            fuzz_t |= ft
            fuzz_all |= fa
            pick(picked, FUZZ_SCRIPT, f)
        if matches(f, BROAD_PATTERNS):
            for c in SMOKE:
                pick(picked, c, f + " (shared: smoke set)")
            hit = True
        if not hit:
            if f.startswith("src/"):
                for c in SMOKE:
                    pick(picked, c, f + " (no test names it: smoke set)")
            else:
                uncovered.append(f)

    order = {c: i for i, c in enumerate(cmds)}
    run = []
    for c in sorted(picked, key=lambda c: order.get(c, len(order))):
        cmd = c
        if c == FUZZ_SCRIPT and not full and not fuzz_all:
            cmd = c + " " + " ".join(t for t in fuzz.targets if t in fuzz_t)
        run.append((cmd, picked[c]))
    skipped = [c for c in cmds if c not in picked]
    return dict(run=run, skipped=skipped, extra=sorted(extra.items()), docs=docs,
                uncovered=uncovered, full=full)


def ci_plan(files):
    """--ci-plan: what CI runs for a pull request changing FILES (a dict)."""
    sel = select(files)
    full = sel["full"] or any(matches(f, CI_FULL_PATTERNS) for f in files)
    if full:
        tests = suite()
    else:
        tests = [c for c, _ in sel["run"]] + [c for c, _ in sel["extra"]]
        if "./tests/test_net.sh" in tests:
            tests.append("NET_MODEL=virtio ./tests/test_net.sh")
    names = {os.path.basename(script_of(c) or "")[:-3] for c in tests}
    m = re.search(r'^ALL="([^"]*)"', read("tests/fuzz/build.sh"), re.M)
    every = m.group(1).split() if m else []
    fuzz = set()
    for c in tests:
        w = c.split()
        if w[0] == FUZZ_SCRIPT:
            fuzz |= set(w[1:]) if len(w) > 1 else set(every)
    for f in files:
        if full or not matches(f, CI_FUZZ_ALL):
            continue
        added = fuzz_added(f) if f == "tests/fuzz/build.sh" else None
        fuzz |= added if added and added <= set(every) else set(every)
    if full:
        fuzz = set(every)
    if "ahci" in fuzz or "tests/fuzz/race_ahci.c" in files:
        fuzz.add("race_ahci")
    return dict(mode="full" if full else "selected", files=len(files), tests=tests,
                windows=[t for t in WINDOWS_NATIVE if full or t in names],
                fuzz=[t for t in every if t in fuzz])


TEST_LIMIT = int(os.environ.get("TEST_LIMIT", "1200"))   # seconds for one test; the slowest take under 500


def end_group(pid):
    try:
        os.killpg(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def run_one(cmd):
    """Run one test command; returns (ok, skip line or None)."""
    print("\n=== %s" % cmd, flush=True)
    p = subprocess.Popen(cmd, shell=True, cwd=ROOT, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, errors="replace",
                         start_new_session=True)
    late = []

    def stop():
        late.append(1)
        end_group(p.pid)
    timer = threading.Timer(TEST_LIMIT, stop)   # a test that hangs fails, and the next ones run
    timer.daemon = True
    timer.start()
    skip, passed, ended = None, False, False
    try:
        for line in p.stdout:
            sys.stdout.write(line)
            sys.stdout.flush()
            if line.startswith("SKIP") and not skip:
                skip = line.strip()
            passed |= line.startswith("PASS")
        ok = p.wait() == 0
        ended = True
    finally:
        timer.cancel()
        if not ended:               # Ctrl-C: the test is in a session of its own
            end_group(p.pid)
    if late:
        print("FAIL: %s: stopped after %d s (TEST_LIMIT)" % (cmd, TEST_LIMIT), flush=True)
        return False, None
    return ok, None if passed else skip


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--base", help="compare with the merge-base of HEAD and this ref")
    ap.add_argument("--files", nargs="*", help="the changed files (instead of asking git)")
    ap.add_argument("--dry-run", action="store_true", help="show the selection, run nothing")
    ap.add_argument("--list", action="store_true", help="with --dry-run: only the commands, one a line")
    ap.add_argument("--extra", action="store_true", help="also run the tests kept out of make test")
    ap.add_argument("--ci-plan", action="store_true", help="print CI's plan for the change as JSON, run nothing")
    ap.add_argument("--old", action="append", default=[], metavar="PATH=FILE",
                    help="the base version of PATH (a fuzz script), instead of the merge-base's")
    a = ap.parse_args()
    global BASE_REF
    BASE_REF = a.base
    for o in a.old:
        k, eq, v = o.partition("=")
        if not eq:
            ap.error("--old PATH=FILE")
        OLD_FILES[k] = v

    if a.files is not None:
        files, where = sorted(set(a.files)), "the given list"
    else:
        mb, files = changed_files(a.base)
        where = "%s (merge-base with %s) + working tree" % (mb[:10], a.base or "origin/bootstrap")
    if a.ci_plan:
        import json
        print(json.dumps(ci_plan(files)))
        return 0
    sel = select(files)
    cmds = [c for c, _ in sel["run"]]
    if a.extra:
        cmds += [c for c, _ in sel["extra"]]

    if a.list:
        print("\n".join(cmds))
        return 0
    print("test-changed: %d file(s) changed since %s" % (len(files), where))
    for c, why in sel["run"]:
        print("  run   %s\n          <- %s" % (c, ", ".join(why[:4]) + (" ..." if len(why) > 4 else "")))
    for c, why in sel["extra"]:
        print("  %s %s (kept out of make test)\n          <- %s"
              % ("run  " if a.extra else "also ", c, ", ".join(why[:4])))
    if sel["docs"]:
        print("  docs only, no check: %s" % " ".join(sel["docs"]))
    if sel["uncovered"]:
        print("  no test covers: %s" % " ".join(sel["uncovered"]))
    if a.dry_run:
        print("test-changed: dry run; %d of %d suite commands selected" %
              (len(sel["run"]), len(sel["run"]) + len(sel["skipped"])))
        return 0
    if not cmds:
        print("test-changed: nothing to run")
        return 0

    print("\n=== make", flush=True)
    if subprocess.run(["make", "--no-print-directory"], cwd=ROOT).returncode != 0:
        print("test-changed: FAIL: make")
        return 1
    results = [(c,) + run_one(c) for c in cmds]

    print("\ntest-changed: summary")
    for c, ok, skip in results:
        print("  %s %s%s" % ("PASS" if ok and not skip else "SKIP" if ok else "FAIL", c,
                             "  (%s)" % skip if ok and skip else ""))
    if sel["skipped"]:
        print("  not run (unaffected): %s" % " ".join(
            (script_of(c) or c).replace("tests/", "") for c in sel["skipped"]))
    failed = [c for c, ok, _ in results if not ok]
    print("test-changed: %d run, %d failed; the full `make test` runs before a push and in CI"
          % (len(results), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
