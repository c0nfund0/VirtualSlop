#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The CodeQL gate (docs/CI_RUNNER.md): fails when an open code-scanning alert
# of security severity Critical or High exists on a branch; Medium and lower
# are listed as warnings. Dismissed alerts (each with its reason, dismissed
# only with the owner's OK: AGENTS.md security rule 11) do not count.
#
#   tools/codeql_gate.sh [--sha SHA] [--wait MINUTES] [--ref REF]
#   tools/codeql_gate.sh --local [--ref REF] [--keep-db]
#
# --sha: wait first until CodeQL has analysed that commit in every language
# it analyses (GitHub's default setup runs on its own after a push), at most
# --wait minutes (default 40); not analysed in time = failure (fail closed).
# An alert that was fixed on the branch only after that commit counts as
# open: the commit still has it.
# --ref: the branch whose alerts count (default refs/heads/bootstrap).
# --local: run the CodeQL CLI on this checkout instead of waiting for GitHub:
# the pinned bundle (tools/fetch_codeql.sh, hashes in tools/third_party.lock)
# analyses the working tree - uncommitted changes included - into
# build/codeql/, and any Critical/High result that GitHub has not dismissed on
# --ref fails the gate. Use it before pushing, so a gate failure does not
# need a round trip. Needs python3; gh + GH_TOKEN + GITHUB_REPOSITORY only for
# the dismissal subtraction (without them no result is subtracted: fail
# closed). --keep-db: reuse build/codeql/db-* (faster, but stale if the
# sources changed - without it the databases are rebuilt).
# Needs gh and jq, GH_TOKEN with security-events: read (and checks: read
# for --sha), GITHUB_REPOSITORY; CODEQL_LANGS (space-separated) overrides the
# language list.
set -eu
SHA= WAIT=40 REF=refs/heads/bootstrap LOCAL=0 KEEPDB=0
while [ $# -gt 0 ]; do
    case $1 in
    --sha) SHA=${2:-}
        case $SHA in ''|*[!0-9a-f]*) echo "::error::codeql_gate: --sha needs a commit, not '$SHA'"; exit 2 ;; esac
        shift 2 ;;
    --wait) WAIT=$2; shift 2 ;;
    --ref) REF=$2; shift 2 ;;
    --local) LOCAL=1; shift ;;
    --keep-db) KEEPDB=1; shift ;;
    *) echo "codeql_gate: unknown argument $1" >&2; exit 2 ;;
    esac
done
SUM=${GITHUB_STEP_SUMMARY:-/dev/null}
# The languages CodeQL's default setup analyses: CODEQL_LANGS, else asked
# (needs the repository's administration read right, which a workflow's
# token does not have), else the four it analysed on 2026-12-19.
# (gh prints an API error's body on stdout: a failed call must not become the list)
LANGS=${CODEQL_LANGS:-}
if [ -z "$LANGS" ] && [ "$LOCAL" = 0 ]; then
    R=${GITHUB_REPOSITORY:?GITHUB_REPOSITORY is not set}
    LANGS=$(gh api "repos/$R/code-scanning/default-setup" --jq '.languages | join(" ")' 2>/dev/null) || LANGS=
fi
case $LANGS in *[!a-z0-9\ -]*) LANGS= ;; esac   # only language names
LANGS=${LANGS:-actions c-cpp python rust}

# One alert per line: severity, number, rule, path:line, url (tsv).
local_analyze() {   # $1 = output file
    command -v python3 >/dev/null || { echo "::error::--local needs python3"; exit 1; }
    [ -x build/third_party/codeql/codeql ] || sh tools/fetch_codeql.sh
    CODEQL=$(pwd)/build/third_party/codeql/codeql
    DB=$(pwd)/build/codeql
    mkdir -p "$DB"
    : >"$1"
    for l in $LANGS; do
        d="$DB/db-$l"
        if [ "$KEEPDB" = 0 ]; then rm -rf "$d"; fi
        [ -d "$d" ] || {
            set -- database create "$d" --language="$l" --source-root=.
            if [ "$l" = c-cpp ]; then
                # --command is split on spaces (no shell quoting), so the
                # build goes in a script. A throwaway build dir: the trace must
                # see the compiles, so they cannot be up to date already
                # (build/ itself holds the CLI and the databases).
                # Linux programs only, as GitHub's autobuild traces them: the
                # Windows files then extract without a compile and produce no
                # spurious cpp/wrong-type-format-argument alerts.
                printf '#!/bin/sh\nrm -rf build/codeql-trace\nexec make -s B=build/codeql-trace build/codeql-trace/vslop build/codeql-trace/vslop-agent\n' >build/codeql-trace.sh
                chmod +x build/codeql-trace.sh
                set -- "$@" --command build/codeql-trace.sh
            fi
            if "$CODEQL" "$@" >"$DB/create-$l.log" 2>&1; then
                echo "codeql_gate --local: database for $l built"
            else
                # rust has no cargo project here (src/rust is built by rustc
                # directly), so its database cannot be traced locally; CI's
                # analysis covers it. Anything else fails closed.
                if [ "$l" = rust ]; then
                    echo "codeql_gate --local: WARNING: rust not analysed locally (no cargo build; see $DB/create-$l.log); CI covers it"
                    continue
                fi
                echo "::error::codeql_gate --local: database for $l failed (see $DB/create-$l.log); the gate fails closed"
                exit 1
            fi
        }
        if ! "$CODEQL" database analyze "$d" --format=sarif-latest --output="$DB/$l.sarif" \
                >"$DB/analyze-$l.log" 2>&1; then
            echo "::error::codeql_gate --local: analysis for $l failed (see $DB/analyze-$l.log); the gate fails closed"
            exit 1
        fi
        python3 - "$DB/$l.sarif" >>"$1" <<'EOF'
import json, sys
s = json.load(open(sys.argv[1]))
for run in s.get("runs", []):
    # the severity is on the rule (runs[].tool.driver.rules[]), not the result
    rules = {x.get("id"): x for x in run.get("tool", {}).get("driver", {}).get("rules", [])}
    for r in run.get("results", []):
        rule = rules.get(r.get("ruleId"), {})
        rp = rule.get("properties") or {}
        sev = rp.get("security-severity") or (r.get("properties") or {}).get("security-severity", "")
        try: sevf = float(sev)
        except ValueError: sevf = {"error": 9.0, "warning": 5.0, "note": 1.0}.get(r.get("level") or rule.get("defaultConfiguration", {}).get("level", ""), 0.0)
        level = "critical" if sevf >= 9 else "high" if sevf >= 7 else "medium" if sevf >= 4 else "low"
        loc = r["locations"][0]["physicalLocation"]
        path = loc["artifactLocation"]["uri"]
        line = loc.get("region", {}).get("startLine", 0)
        print("%s\t-\t%s\t%s:%d\t" % (level, r.get("ruleId", "?"), path, line))
EOF
        echo "codeql_gate --local: $l analysed ($(wc -l <"$1") results so far)"
    done
}

if [ "$LOCAL" = 1 ]; then
    echo "codeql_gate --local: analysing this checkout ($LANGS)"
    AF=build/codeql/alerts.tsv
    local_analyze "$AF"
    ALERTS_ALL=$(cat "$AF")
    ALERTS=$ALERTS_ALL
    # Subtract what GitHub has dismissed on the ref (rule + path), so a local
    # run agrees with the CI gate. Without gh/GH_TOKEN nothing is subtracted.
    if command -v gh >/dev/null 2>&1 && [ -n "${GITHUB_REPOSITORY:-}" ]; then
        R=$GITHUB_REPOSITORY
        # the API wants the branch name, not a remote-tracking ref
        APIREF=${REF#origin/}
        DIS=$(gh api --paginate "repos/$R/code-scanning/alerts?state=closed&ref=$APIREF&per_page=100" \
            --jq '.[] | select(.dismissed_by) | [.rule.id, (.most_recent_instance.location.path // "?")] | @tsv' 2>/dev/null) || DIS=
        if [ -n "$DIS" ]; then
            n0=$(printf '%s\n' "$ALERTS" | grep -c . || true)
            printf '%s\n' "$DIS" >"$DB/dismissed.tsv"
            ALERTS=$(awk -F'\t' '
                NR == FNR { dis[$1 "\t" $2] = 1; next }
                NF && !(($3 "\t" substr($4, 1, index($4, ":") - 1)) in dis) { print }' "$DB/dismissed.tsv" "$AF")
            echo "codeql_gate --local: $(printf '%s\n' "$DIS" | grep -c . || true) dismissed alert(s) on $REF subtracted; $(printf '%s\n' "$ALERTS" | grep -c . || true) of $n0 local result(s) left"
        fi
    else
        echo "codeql_gate --local: no gh/GH_TOKEN/GITHUB_REPOSITORY: dismissed alerts on $REF are NOT subtracted"
    fi
    # The gate's contract is "no open Critical/High on the ref". GitHub tracks
    # alerts per ref: a dismissal on the base ref does NOT carry to a new alert
    # instance on a PR (e.g. a newly added run step after an untrusted
    # checkout is a new poisonable-step alert, however many of that rule were
    # dismissed on the base). So --local fails on Critical/High on the LINES
    # this checkout changes vs the merge-base with --ref (uncommitted included)
    # regardless of dismissals - matching what the PR gate reports as "new
    # alerts in code changed by this pull request". Dismissals are subtracted
    # only outside the changed lines; everything else is listed as a warning.
    # (The CLI's whole-tree results differ from GitHub's anyway - different
    # build trace - so unchanged files are only warnings.) CI's whole-branch
    # gate stays authoritative.
    base=$(git merge-base HEAD "origin/${REF#refs/heads/}" 2>/dev/null || git merge-base HEAD "$REF" 2>/dev/null || echo HEAD)
    { git diff --unified=0 "$base" -- 2>/dev/null | awk '
          /^\+\+\+ b\// { f = substr($0, 7) }
          /^@@/ {
              t = $3; sub(/^\+/, "", t); split(t, m, ",")
              start = m[1] + 0; n = (m[2] == "" ? 1 : m[2] + 0)
              for (i = 0; i < n; i++) print f "\t" (start + i)
          }'
      git ls-files -o --exclude-standard 2>/dev/null | awk '{ print $0 "\t*" }'
    } | LC_ALL=C sort -u >"$DB/changedlines.txt"
    bad=$(printf '%s\n' "$ALERTS_ALL" | awk -F'\t' 'NR == FNR { cl[$1 "\t" $2] = 1; next }
        NF && ($1 == "critical" || $1 == "high") {
            n = split($4, p, ":"); line = (n >= 2 ? p[2] : 0) + 0
            if ((p[1] "\t" line) in cl || (p[1] "\t*") in cl) print
        }' "$DB/changedlines.txt" -)
    warn=$(printf '%s\n' "$ALERTS" | awk -F'\t' 'NF && $1 != "critical" && $1 != "high"')
    {
        echo "## CodeQL gate (--local, this checkout vs $base; dismissals from $REF)"
        echo
        echo "Critical/High in changed files: $(printf '%s' "$bad" | grep -c . || true); other local results: $(printf '%s' "$warn" | grep -c . || true); Critical/High elsewhere in the tree: $(printf '%s\n' "$ALERTS" | awk -F'\t' 'NF && ($1 == "critical" || $1 == "high")' | grep -c . || true)"
        echo
        printf '%s\n' "$bad" "$warn" | awk -F'\t' 'NF { print "- **" $1 "** `" $3 "` " $4 }'
    } >>"$SUM"
    printf '%s\n' "$warn" | awk -F'\t' 'NF { print "::warning file=" substr($4, 1, index($4, ":") - 1) "::CodeQL local " $1 " " $3 }'
    if [ -n "$bad" ]; then
        printf '%s\n' "$bad" | awk -F'\t' 'NF { print "::error file=" substr($4, 1, index($4, ":") - 1) "::CodeQL local " $1 " " $3 " at " $4 }'
        echo "codeql_gate --local: Critical/High alerts in this checkout: fix them, or dismiss each on GitHub with its reason (owner's OK)"
        exit 1
    fi
    echo "codeql_gate --local: no Critical/High alert in this checkout"
    exit 0
fi

R=${GITHUB_REPOSITORY:?GITHUB_REPOSITORY is not set}
if [ -n "$SHA" ]; then
    echo "waiting for CodeQL on $SHA ($LANGS), at most $WAIT minutes"
    end=$(( $(date +%s) + WAIT * 60 ))
    while :; do
        # The commit's own "Analyze (LANG)" check runs, finished successfully
        # (the analyses list cannot be filtered by commit; needs checks: read).
        done_langs=$(gh api "repos/$R/commits/$SHA/check-runs?per_page=100" \
            --jq '[.check_runs[] | select(.status == "completed" and .conclusion == "success")
                   | .name | capture("^Analyze \\((?<l>[^)]+)\\)$").l] | unique | join(" ")' 2>/dev/null) || done_langs=
        missing=
        for l in $LANGS; do
            case " $done_langs " in *" $l "*) ;; *) missing="$missing $l" ;; esac
        done
        [ -z "$missing" ] && break
        if [ "$(date +%s)" -ge "$end" ]; then
            echo "::error::CodeQL has not analysed $SHA in time (missing:$missing); the gate fails closed"
            exit 1
        fi
        sleep 60
    done
    echo "CodeQL has analysed $SHA ($LANGS)"
    # When each language's first good analysis of it ended, as one JSON
    # object: what was fixed later in that language is still in this commit
    # (a repeated analysis must not move the time: filter=all, the first)
    DONE=$(gh api "repos/$R/commits/$SHA/check-runs?per_page=100&filter=all" \
        --jq 'if (.total_count // 0) > 100 then empty else . end | [.check_runs[] | select(.status == "completed" and .conclusion == "success")
               | {l: (.name | capture("^Analyze \\((?<l>[^)]+)\\)$").l), t: .completed_at}]
              | group_by(.l) | map({key: .[0].l, value: (map(.t) | min)}) | from_entries | tojson' 2>/dev/null) || DONE=
    case $DONE in
    '{"'*'":"20'*'Z"}') ;;
    *) echo "::error::cannot read when CodeQL analysed $SHA; the gate fails closed"; exit 1 ;;
    esac
fi

ALERTS=$(gh api --paginate "repos/$R/code-scanning/alerts?state=open&ref=$REF&per_page=100" \
    --jq '.[] | [(.rule.security_severity_level // .rule.severity // "none"), (.number|tostring), .rule.id,
          ((.most_recent_instance.location.path // "?") + ":" + ((.most_recent_instance.location.start_line // 0)|tostring)), .html_url] | @tsv') ||
    { echo "::error::cannot read the code-scanning alerts (the token needs security-events: read); the gate fails closed"; exit 1; }
if [ -n "$SHA" ]; then
    LATER=$(gh api --paginate "repos/$R/code-scanning/alerts?state=fixed&ref=$REF&per_page=100" \
        --jq "$DONE"' as $done | .[]
              | (((.most_recent_instance.category // "") | ltrimstr("/language:")) as $l | $done[$l] // ([$done[]] | min)) as $t
              | select((.fixed_at // "9") > $t) | [(.rule.security_severity_level // .rule.severity // "none"), (.number|tostring), .rule.id,
              ((.most_recent_instance.location.path // "?") + ":" + ((.most_recent_instance.location.start_line // 0)|tostring) + " (fixed after this commit)"), .html_url] | @tsv') ||
        { echo "::error::cannot read the fixed code-scanning alerts; the gate fails closed"; exit 1; }
    ALERTS=$(printf '%s\n%s\n' "$ALERTS" "$LATER" | awk 'NF')
fi
bad=$(printf '%s\n' "$ALERTS" | awk -F'\t' '$1 == "critical" || $1 == "high"')
warn=$(printf '%s\n' "$ALERTS" | awk -F'\t' 'NF && $1 != "critical" && $1 != "high"')
{
    echo "## CodeQL gate ($REF)"
    echo
    echo "Critical/High open: $(printf '%s' "$bad" | grep -c . || true); other open: $(printf '%s' "$warn" | grep -c . || true)"
    echo
    printf '%s\n' "$bad" "$warn" | awk -F'\t' 'NF { print "- **" $1 "** #" $2 " `" $3 "` " $4 " " $5 }'
} >>"$SUM"
printf '%s\n' "$warn" | awk -F'\t' 'NF { print "::warning file=" substr($4, 1, index($4, ":") - 1) "::CodeQL #" $2 " " $1 " " $3 }'
if [ -n "$bad" ]; then
    printf '%s\n' "$bad" | awk -F'\t' 'NF { print "::error file=" substr($4, 1, index($4, ":") - 1) "::CodeQL #" $2 " " $1 " " $3 " at " $4 }'
    echo "codeql_gate: open Critical/High alerts: fix them, or dismiss each with its reason (owner's OK)"
    exit 1
fi
echo "codeql_gate: no open Critical/High alert on $REF"
