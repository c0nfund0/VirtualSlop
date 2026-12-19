#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The CodeQL gate (docs/CI_RUNNER.md): fails when an open code-scanning alert
# of security severity Critical or High exists on a branch; Medium and lower
# are listed as warnings. Dismissed alerts (each with its reason, dismissed
# only with the owner's OK: AGENTS.md security rule 11) do not count.
#
#   tools/codeql_gate.sh [--sha SHA] [--wait MINUTES] [--ref REF]
#
# --sha: wait first until CodeQL has analysed that commit in every language
# it analyses (GitHub's default setup runs on its own after a push), at most
# --wait minutes (default 40); not analysed in time = failure (fail closed).
# --ref: the branch whose alerts count (default refs/heads/bootstrap).
# Needs gh and jq, GH_TOKEN with security-events: read (and checks: read
# for --sha), GITHUB_REPOSITORY;
# CODEQL_LANGS (space-separated) overrides the language list.
set -eu
SHA= WAIT=40 REF=refs/heads/bootstrap
while [ $# -gt 0 ]; do
    case $1 in
    --sha) SHA=$2; shift 2 ;;
    --wait) WAIT=$2; shift 2 ;;
    --ref) REF=$2; shift 2 ;;
    *) echo "codeql_gate: unknown argument $1" >&2; exit 2 ;;
    esac
done
R=${GITHUB_REPOSITORY:?GITHUB_REPOSITORY is not set}
SUM=${GITHUB_STEP_SUMMARY:-/dev/null}
# The languages CodeQL's default setup analyses: CODEQL_LANGS, else asked
# (needs the repository's administration read right, which a workflow's
# token does not have), else the four it analysed on 2026-12-19.
# (gh prints an API error's body on stdout: a failed call must not become the list)
LANGS=${CODEQL_LANGS:-}
if [ -z "$LANGS" ]; then
    LANGS=$(gh api "repos/$R/code-scanning/default-setup" --jq '.languages | join(" ")' 2>/dev/null) || LANGS=
fi
case $LANGS in *[!a-z0-9\ -]*) LANGS= ;; esac   # only language names
LANGS=${LANGS:-actions c-cpp python rust}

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
fi

ALERTS=$(gh api --paginate "repos/$R/code-scanning/alerts?state=open&ref=$REF&per_page=100" \
    --jq '.[] | [(.rule.security_severity_level // .rule.severity // "none"), (.number|tostring), .rule.id,
          ((.most_recent_instance.location.path // "?") + ":" + ((.most_recent_instance.location.start_line // 0)|tostring)), .html_url] | @tsv'') ||
    { echo "::error::cannot read the code-scanning alerts (the token needs security-events: read); the gate fails closed"; exit 1; }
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
