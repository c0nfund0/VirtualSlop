#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ci_reuse.py - has CI already tested this code? (docs/CI_RUNNER.md "Test
each code version once"; owner, 2026-12-22.)

CI tests a change on its pull request, and used to test the same code again
after the merge, every night and for the release. This answers, from
GitHub's own records (the REST API, this repository's runs only), whether a
run that passed already covered the code at a commit, so the workflows can
skip the repeat. "The same code" means: the commits differ in docs only -
the files tools/test_changed.py treats as docs (DOC_PATTERNS: *.md, docs/,
licences, .github/) except .github/workflows/, which count as code.

Every answer fails safe: whatever cannot be shown (an API error, a compare
too large to list, a fork's run, no run found) means "not tested", and the
caller runs the tests.

  docs-only BASE HEAD       exit 0 when BASE..HEAD changes docs only
  docs-files                exit 0 when every file named on stdin (one a
                            line, e.g. git diff --name-only) is docs; no
                            API call
  merge-tested WF SHA       SHA a merge into bootstrap of a pull request that
                            was up to date with it, and WF (a workflow file)
                            passed on that pull request: prints the run's URL
  full-tested SHA           a full test run (nightly linux-tests, or a
                            release) passed on a commit whose code is SHA's:
                            prints the run's URL
  last-success WF EVENT     the head SHA of WF's last successful EVENT run on
                            bootstrap (empty if none)

Needs GH_TOKEN (actions: read, contents: read) and GITHUB_REPOSITORY.
"""
import fnmatch
import json
import os
import sys
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_changed import DOC_PATTERNS  # noqa: E402  (the same docs as the selector's)

BRANCH = "bootstrap"
FULL_RUNS = [("linux-tests.yml", "schedule"), ("release.yml", None)]
SCAN = 5   # candidate runs looked at per workflow


def is_doc(path):
    """A file whose change needs no test run."""
    if path.startswith(".github/workflows/"):
        return False
    return any(fnmatch.fnmatch(path, p) for p in DOC_PATTERNS)


def api(path):
    url = os.environ.get("GITHUB_API_URL", "https://api.github.com") + path
    req = urllib.request.Request(url, headers={
        "Authorization": "Bearer " + os.environ["GH_TOKEN"],
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "vslop-ci-reuse"})
    with urllib.request.urlopen(req, timeout=30) as r:
        return json.load(r)


def repo():
    return os.environ["GITHUB_REPOSITORY"]


def docs_only(base, head):
    """(True, why) when base..head changes docs only; never True on doubt."""
    if base == head:
        return True, "same commit"
    c = api("/repos/%s/compare/%s...%s?per_page=100" % (repo(), base, head))
    if c.get("status") not in ("ahead", "identical"):
        return False, "%s is not an ancestor of %s (%s)" % (base[:12], head[:12], c.get("status"))
    lst, n = c.get("files"), c.get("total_commits")
    if not isinstance(lst, list) or type(n) is not int or n < 0 or \
            not all(isinstance(f, dict) and isinstance(f.get("filename"), str) and f["filename"] for f in lst):
        return False, "GitHub's answer is not complete"
    if any(f.get("status") == "renamed" and not f.get("previous_filename") for f in lst):
        return False, "GitHub's answer does not say what a file was called before"
    if (c["status"] == "identical") != (n == 0) or (n == 0 and lst):
        return False, "GitHub's answer contradicts itself"
    files = [f["filename"] for f in lst]
    files += [f.get("previous_filename") for f in lst if f.get("previous_filename")]
    if len(lst) >= 300 or n > 250:
        return False, "too large a change to list"
    code = [f for f in files if not is_doc(f)]
    if code:
        return False, "code changed: " + " ".join(code[:5]) + (" ..." if len(code) > 5 else "")
    return True, "docs only: " + (" ".join(files[:5]) if files else "no files")


def runs(wf, **q):
    qs = "&".join("%s=%s" % kv for kv in q.items() if kv[1] is not None)
    r = api("/repos/%s/actions/workflows/%s/runs?%s" % (repo(), wf, qs))
    return [w for w in r.get("workflow_runs", [])
            if w.get("conclusion") == "success"
            and (w.get("head_repository") or {}).get("full_name") == repo()]


def merge_tested(wf, sha):
    c = api("/repos/%s/commits/%s" % (repo(), sha))
    parents = [p["sha"] for p in c.get("parents", [])]
    if len(parents) != 2:
        return None, "not a merge commit"
    base, head = parents
    up, why = docs_only(base, head)   # the pull request contained bootstrap's tip
    if not up and "not an ancestor" in why:
        return None, "the pull request was not up to date with %s: %s" % (BRANCH, why)
    for w in runs(wf, head_sha=head, event="pull_request", status="success", per_page=SCAN):
        return w["html_url"], "the pull request's run on %s passed" % head[:12]
    return None, "no passing %s run on the pull request's head %s" % (wf, head[:12])


def full_tested(sha):
    seen = set()
    for wf, ev in FULL_RUNS:
        q = dict(branch=BRANCH, status="success", per_page=SCAN)
        if ev:
            q["event"] = ev
        for w in runs(wf, **q):
            s = w["head_sha"]
            if s in seen:
                continue
            seen.add(s)
            ok, why = docs_only(s, sha)
            if ok:
                return w["html_url"], "%s on %s, %s" % (wf, s[:12], why)
    return None, "no full run on code the same as %s" % sha[:12]


def last_success(wf, event):
    for w in runs(wf, branch=BRANCH, event=event, status="success", per_page=1):
        return w["head_sha"]
    return ""


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    cmd, a = argv[1], argv[2:]
    try:
        if cmd == "docs-files" and not a:
            files = [l.strip() for l in sys.stdin if l.strip()]
            code = [f for f in files if not is_doc(f)]
            print("code changed: " + " ".join(code[:5]) if code else "docs only: %d file(s)" % len(files))
            return 1 if code else 0
        if cmd == "docs-only" and len(a) == 2:
            ok, why = docs_only(*a)
            print(why)
            return 0 if ok else 1
        if cmd == "merge-tested" and len(a) == 2:
            url, why = merge_tested(*a)
        elif cmd == "full-tested" and len(a) == 1:
            url, why = full_tested(a[0])
        elif cmd == "last-success" and len(a) == 2:
            print(last_success(*a))
            return 0
        else:
            print(__doc__.strip(), file=sys.stderr)
            return 2
    except (urllib.error.URLError, OSError, KeyError, ValueError) as e:
        print("cannot tell (%s): run the tests" % e, file=sys.stderr)
        return 1
    print(why, file=sys.stderr)
    if url:
        print(url)
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
