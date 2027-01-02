#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/ci_reuse.py
# tools/ci_reuse.py, offline: GitHub's API is a fake, so every rule that
# lets CI skip a test run is checked, and that each doubt runs the tests -
# a fork's run, a pull request that was behind bootstrap, a compare too
# large to list, a workflow file among the changes, an API error.
set -e
cd "$(dirname "$0")/.."
python3 -I - <<'EOF'
import io, os, sys, urllib.error
sys.path.insert(0, "tools")
os.environ["GITHUB_REPOSITORY"] = "me/repo"   # forced: CI sets the real one
os.environ["GH_TOKEN"] = "x"
import ci_reuse as c

fails = checks = 0
def check(cond, what):
    global fails, checks
    checks += 1
    if not cond:
        fails += 1
        print("FAIL:", what)

# --- which files are docs
for f in ["README.md", "docs/USAGE.md", "CHANGELOG.md", "LICENSE", ".github/dependabot.yml", "docs/a/b.png"]:
    check(c.is_doc(f), "docs: " + f)
for f in ["src/vslop.c", "tests/test_x.sh", "Makefile", "tools/ci_reuse.py", ".github/workflows/fuzz.yml"]:
    check(not c.is_doc(f), "code: " + f)

# --- a fake API
API = {}
def fake(path):
    for k, v in API.items():
        if path.startswith(k):
            if isinstance(v, Exception):
                raise v
            return v
    raise urllib.error.URLError("no fake for " + path)
c.api = fake
R = "/repos/me/repo"
def cmp(status, files, commits=1):
    return {"status": status, "total_commits": commits, "files": [{"filename": f} for f in files]}
def run(sha, repo="me/repo", url="u"):
    return {"conclusion": "success", "head_sha": sha, "html_url": url, "head_repository": {"full_name": repo}}

# docs_only
API = {R + "/compare/a...b": cmp("ahead", ["docs/x.md", "README.md"])}
check(c.docs_only("a", "b")[0], "docs-only change")
API = {R + "/compare/a...b": cmp("ahead", ["docs/x.md", "src/vslop.c"])}
check(not c.docs_only("a", "b")[0], "a code file: not docs only")
API = {R + "/compare/a...b": cmp("ahead", [".github/workflows/linux-tests.yml"])}
check(not c.docs_only("a", "b")[0], "a workflow: not docs only")
API = {R + "/compare/a...b": cmp("diverged", ["README.md"])}
check(not c.docs_only("a", "b")[0], "not an ancestor: not docs only")
API = {R + "/compare/a...b": cmp("ahead", ["README.md"] * 300)}
check(not c.docs_only("a", "b")[0], "300 files (the API's list limit): not docs only")
API = {R + "/compare/a...b": {"status": "ahead", "total_commits": 1,
                              "files": [{"filename": "docs/x.md", "previous_filename": "src/x.c"}]}}
check(not c.docs_only("a", "b")[0], "a code file renamed into docs/: not docs only")
check(c.docs_only("a", "a")[0], "the same commit")
# security review C4: an answer with something missing is no proof
ok = cmp("ahead", ["docs/x.md"])
for k in ("files", "total_commits"):
    API = {R + "/compare/a...b": {x: v for x, v in ok.items() if x != k}}
    check(not c.docs_only("a", "b")[0], "no %s in the answer: not docs only" % k)
for bad in ({"files": None}, {"files": [{}]}, {"files": ["docs/x.md"]},
            {"files": [{"filename": "docs/x.md", "status": "renamed"}]}, {"total_commits": "1"}, {"total_commits": None}, {"total_commits": 0}):
    API = {R + "/compare/a...b": dict(ok, **bad)}
    check(not c.docs_only("a", "b")[0], "%r: not docs only" % bad)
API = {R + "/compare/a...b": cmp("identical", [], 0)}
check(c.docs_only("a", "b")[0], "a complete 'identical' answer")
API = {R + "/compare/a...b": cmp("identical", ["src/vslop.c"], 0)}
check(not c.docs_only("a", "b")[0], "'identical' with a file: not docs only")

# merge_tested
M = R + "/commits/m"
API = {M: {"parents": [{"sha": "p1"}, {"sha": "p2"}]},
       R + "/compare/p1...p2": cmp("ahead", ["src/vslop.c"]),
       R + "/actions/workflows/linux-tests.yml/runs": {"workflow_runs": [run("p2", url="PR")]}}
check(c.merge_tested("linux-tests.yml", "m")[0] == "PR", "up-to-date pull request whose run passed: reused")
API[R + "/actions/workflows/linux-tests.yml/runs"] = {"workflow_runs": [run("p2", repo="fork/repo")]}
check(c.merge_tested("linux-tests.yml", "m")[0] is None, "a fork's run: not reused")
API[R + "/actions/workflows/linux-tests.yml/runs"] = {"workflow_runs": [dict(run("p2"), conclusion="failure")]}
check(c.merge_tested("linux-tests.yml", "m")[0] is None, "a failed run: not reused")
API[R + "/actions/workflows/linux-tests.yml/runs"] = {"workflow_runs": [run("p2")]}
API[R + "/compare/p1...p2"] = cmp("diverged", ["src/vslop.c"])
check(c.merge_tested("linux-tests.yml", "m")[0] is None, "pull request behind bootstrap: not reused")
API = {M: {"parents": [{"sha": "p1"}]}}
check(c.merge_tested("linux-tests.yml", "m")[0] is None, "not a merge commit: not reused")

# full_tested: the nightly's commit differs in docs only / in code
API = {R + "/actions/workflows/linux-tests.yml/runs": {"workflow_runs": [run("n1", url="NIGHT")]},
       R + "/actions/workflows/release.yml/runs": {"workflow_runs": []},
       R + "/compare/n1...h": cmp("ahead", ["CHANGELOG.md"])}
check(c.full_tested("h")[0] == "NIGHT", "nightly on the same code: reused")
API[R + "/compare/n1...h"] = cmp("ahead", ["src/dev/dev_fw.c"])
check(c.full_tested("h")[0] is None, "code changed since the nightly: not reused")
API[R + "/actions/workflows/release.yml/runs"] = {"workflow_runs": [run("r1", url="REL")]}
API[R + "/compare/r1...h"] = cmp("identical", [], 0)
check(c.full_tested("h")[0] == "REL", "a release on the same code: reused")

# the command line: an API error means "run the tests"
API = {R + "/commits/m": urllib.error.HTTPError("u", 403, "rate limited", {}, None)}
err, sys.stderr = sys.stderr, io.StringIO()
rc = c.main(["ci_reuse.py", "merge-tested", "linux-tests.yml", "m"])
sys.stderr = err
check(rc == 1, "an API error: exit 1, the tests run")
sys.stdin = io.StringIO("docs/x.md\nREADME.md\n")
out, sys.stdout = sys.stdout, io.StringIO()
rc1 = c.main(["ci_reuse.py", "docs-files"])
sys.stdin = io.StringIO("docs/x.md\nsrc/vslop.c\n")
rc2 = c.main(["ci_reuse.py", "docs-files"])
sys.stdout = out
check(rc1 == 0 and rc2 == 1, "docs-files: 0 for docs, 1 with a code file")

print("%d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
EOF
echo "PASS: tools/ci_reuse.py (offline, fake API)"
