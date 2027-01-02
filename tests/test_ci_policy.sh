#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: .github/workflows/release.yml .github/workflows/whp-bench.yml .github/CODEOWNERS docs/REVIEW_POLICY.md tools/codeql_gate.sh tools/release_tool.py
# Who and what may release, offline (security review of 0.7.0-rc1, C1-C3, C7):
#  - release.yml's version check, run as it stands there: a tag that does
#    not match the version stops the job, and no tag reaches its outputs;
#  - tools/codeql_gate.sh with a made-up GitHub: the scan must be of the
#    released commit, in every language, and an alert fixed only later
#    counts;
#  - the owner's own machine runs bootstrap only;
#  - CODEOWNERS and docs/REVIEW_POLICY.md name the same paths, every one
#    exists, and the borders to the host are among them.
set -e
cd "$(dirname "$0")/.."
B=build/ci-policy-test
rm -rf $B; mkdir -p $B/bin
fail() { echo "FAIL: CI policy: $*"; exit 1; }

# 1. the step "Check the version, ..." from the workflow file, as GitHub runs it (bash -e)
awk '/- name: Check the version, the commit/ { s = 1 } s && /^        run: \|/ { r = 1; next }
     r && !/^          / && NF { exit } r { sub(/^          /, ""); print }' .github/workflows/release.yml >$B/check.sh
grep -q "tag-check" $B/check.sh || fail "the version check is not found in release.yml"
: >$B/out
TAG=v99.98.97 GITHUB_OUTPUT=$B/out GITHUB_SHA=HEAD GITHUB_REPOSITORY=me/repo bash -e $B/check.sh >$B/check.log 2>&1 &&
    fail "a tag that does not match the version passes release.yml's check"
grep -q "does not match src/version.h" $B/check.log || { cat $B/check.log; fail "the check stopped for another reason"; }
grep -q "^tag=" $B/out && fail "the refused tag reached the job's outputs"

# 2. the scan gate
if command -v jq >/dev/null; then
    cat >$B/bin/gh <<'EOF'
#!/bin/sh
# gh api [--paginate] URL --jq FILTER, from $FAKE/NAME.json
q=.
while [ $# -gt 0 ]; do case $1 in --jq) q=$2; shift 2 ;; api|--paginate) shift ;; *) u=$1; shift ;; esac; done
case $u in
*/check-runs*) f=checks ;; *state=open*) f=open ;; *state=fixed*) f=fixed ;; *) exit 1 ;;
esac
[ -f "$FAKE/$f.json" ] || exit 1
jq -r "$q" "$FAKE/$f.json"
EOF
    chmod +x $B/bin/gh
    run_() { printf '{"name":"Analyze (%s)","status":"%s","conclusion":%s,"completed_at":"2027-01-02T10:0%s:00Z"}' "$1" "$2" "$3" "$4"; }
    OKS='"success"'
    full="$(run_ c-cpp completed "$OKS" 5),$(run_ python completed "$OKS" 1)"
    alert() { printf '{"number":7,"html_url":"u","fixed_at":%s,"rule":{"id":"cpp/x","security_severity_level":"%s"},"most_recent_instance":{"category":"/language:%s","location":{"path":"src/a.c","start_line":3}}}' "$1" "$2" "${3-c-cpp}"; }
    # $1 what, $2 pass|stop, $3 check runs, $4 open alerts, $5 fixed alerts
    gate() {
        printf '{"check_runs":[%s]}' "$3" >$B/checks.json; printf '[%s]' "$4" >$B/open.json; printf '[%s]' "$5" >$B/fixed.json
        r=pass
        FAKE=$B PATH="$(pwd)/$B/bin:$PATH" GITHUB_REPOSITORY=me/repo CODEQL_LANGS="c-cpp python" \
            sh tools/codeql_gate.sh --sha ${SHA_-abc} --wait 0 >$B/gate.log 2>&1 || r=stop
        [ $r = "$2" ] || { cat $B/gate.log; fail "scan gate: $1: $r, not $2"; }
    }
    gate "analysed, no alert" pass "$full" "" ""
    gate "an open High alert" stop "$full" "$(alert null high)" ""
    gate "a Medium one" pass "$full" "$(alert null medium)" ""
    gate "fixed before this commit" pass "$full" "" "$(alert '"2027-01-02T09:00:00Z"' high)"
    gate "fixed only after this commit" stop "$full" "" "$(alert '"2027-01-02T11:00:00Z"' high)"
    gate "fixed in Python before C++ was done, after Python was" stop "$full" "" "$(alert '"2027-01-02T10:03:00Z"' high python)"
    gate "fixed by this very commit in C++" pass "$full" "" "$(alert '"2027-01-02T10:04:30Z"' high c-cpp)"
    gate "a repeated analysis does not move the time" stop "$full,$(run_ c-cpp completed "$OKS" 9)" "" "$(alert '"2027-01-02T10:07:00Z"' high)"
    gate "a fix whose language is not said" stop "$full" "" "$(alert '"2027-01-02T10:03:00Z"' high '')"
    FAKE=$B PATH="$(pwd)/$B/bin:$PATH" GITHUB_REPOSITORY=me/repo sh tools/codeql_gate.sh --sha "" >/dev/null 2>&1 && fail "scan gate: an empty --sha"
    gate "a language missing" stop "$(run_ c-cpp completed "$OKS" 5)" "" ""
    gate "an analysis not finished" stop "$(run_ c-cpp in_progress null 5),$(run_ python completed "$OKS" 1)" "" ""
    gate "an analysis that failed" stop "$(run_ c-cpp completed '"failure"' 5),$(run_ python completed "$OKS" 1)" "" ""
    G="the scan gate"
else G="the scan gate skipped (no jq)"; fi
grep -q 'codeql_gate.sh --sha "$SHA"' .github/workflows/release.yml || fail "release.yml does not ask for the released commit's scan"

# 3. the owner's machine
grep -q "^    if: .*github.ref == 'refs/heads/bootstrap' && vars.WHP_RUNNER == 'on'$" .github/workflows/whp-bench.yml ||
    fail "whp-bench.yml runs other branches on the owner's machine"

# 4. who reviews what
python3 - <<'EOF' || exit 1
import glob, re, sys
own = {l.split()[0].lstrip("/") for l in open(".github/CODEOWNERS") if l.startswith("/")}
pol = set()
for l in open("docs/REVIEW_POLICY.md", encoding="utf-8"):
    if l.startswith("| `"):
        pol |= set(re.findall(r"`([^`]+)`", l.split("|")[1]))
bad = ["%s is only in %s" % (p, "CODEOWNERS" if p in own else "REVIEW_POLICY.md") for p in sorted(own ^ pol)]
bad += ["%s does not exist" % p for p in sorted(own) if not glob.glob(p)]
def owned(f): return any(f.startswith(p) if p.endswith("/") else f in glob.glob(p) for p in own)
for f in ("src/host/win_acl.h", "src/host/hcs_win.c", "src/host/sandbox_posix.c", "src/core/profile.c", "src/core/guest_mem.c", "src/bios/bios_disk.c",
          "src/dev/dev_nvme.c", "src/net/net_user.c", "src/disk/xml_lite.c", "src/ctl/control.c", "tools/guest-agent/vslop-agent.c",
          "tools/guest-tools/windows/install.ps1", "tools/codeql_gate.sh", "tools/ovmf.lock", ".github/workflows/release.yml"):
    if not owned(f): bad.append("%s has no owner" % f)
for b in bad: print("FAIL: CI policy: " + b)
sys.exit(1 if bad else 0)
EOF
echo "PASS: CI policy: the release's version check, $G, the owner's machine, who reviews what"
