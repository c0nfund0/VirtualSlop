#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/fetch_pinned.sh tools/third_party.lock tools/ovmf.lock
# The pinned-source fetcher, offline: local git repositories and tarballs
# stand in for upstream (VSLOP_LOCK points it at a test lock). A git: pin
# takes the tag's tree (tag = VERSION, or the line's 5th field) only when the tag names the pinned commit (an
# annotated tag too); a moved tag, a wrong commit, a missing tag, a bad
# pin and a tarball with the wrong SHA-256 are refused and leave nothing.
set -e
cd "$(dirname "$0")/.."
F=$(pwd)/tools/fetch_pinned.sh
B=$(pwd)/build/fetch-pinned-test
rm -rf "$B"; mkdir -p "$B"
n=0; bad=0
ok() { n=$((n+1)); }
no() { n=$((n+1)); bad=$((bad+1)); echo "FAIL: $*"; }
G="git -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false -c tag.gpgsign=false"
# upstream: two commits, an annotated tag 1.0 on the first, a lightweight 2.0 on the second
U=$B/up
mkdir -p "$U"; $G -C "$U" init -q
echo "licence one" >"$U/COPYING"; echo v1 >"$U/f"; $G -C "$U" add -A; $G -C "$U" commit -q -m one
C1=$($G -C "$U" rev-parse HEAD); $G -C "$U" tag -a 1.0 -m 'release 1.0'
echo v2 >"$U/f"; $G -C "$U" commit -q -am two
C2=$($G -C "$U" rev-parse HEAD); $G -C "$U" tag 2.0
# a tarball
mkdir -p "$B/t/pkg-3.0"; echo tar >"$B/t/pkg-3.0/f"; tar -C "$B/t" -czf "$B/pkg.tar.gz" pkg-3.0
TS=$(sha256sum "$B/pkg.tar.gz" | cut -c1-64)
mkdir -p "$B/t2/a" "$B/t2/b"; tar -C "$B/t2" -czf "$B/two.tar.gz" a b
T2=$(sha256sum "$B/two.tar.gz" | cut -c1-64)
L=$B/lock
cat >"$L" <<L
# test lock
up 1.0 git:$C1 file://$U
light 2.0 git:$C2 file://$U
vtag 1.0.0 git:$C1 file://$U 1.0
badtag 1.0.0 git:$C1 file://$U 1.0;x
wrong 1.0 git:$C2 file://$U
missing 9.9 git:$C1 file://$U
short 1.0 git:abc file://$U
pkg 3.0 $TS file://$B/pkg.tar.gz
badsum 3.0 $(printf '0%.0s' $(seq 64)) file://$B/pkg.tar.gz
two 1.0 $T2 file://$B/two.tar.gz
L
export VSLOP_LOCK=$L
O=$B/out
r=$($F up "$O" 2>/dev/null) && [ "$r" = "$O/up-1.0" ] && [ "$(cat "$O/up-1.0/f")" = v1 ] && [ ! -e "$O/up-1.0/.git" ] && ok || no "annotated tag on the pinned commit: $r"
r=$($F light "$O" 2>/dev/null) && [ "$(cat "$O/light-2.0/f")" = v2 ] && ok || no "lightweight tag"
r=$($F vtag "$O" 2>/dev/null) && [ "$r" = "$O/vtag-1.0.0" ] && [ "$(cat "$r/f")" = v1 ] && ok || no "a TAG field other than the version: $r"
$F badtag "$O" >/dev/null 2>&1 && no "a tag with a ; was taken" || ok
$F wrong "$O" >/dev/null 2>"$B/e" && no "a tag on another commit was taken" || { grep -q 'refused' "$B/e" && [ ! -e "$O/wrong-1.0" ] && ok || no "wrong commit: $(cat "$B/e")"; }
$F missing "$O" >/dev/null 2>&1 && no "a missing tag was taken" || { [ ! -e "$O/missing-9.9" ] && ok || no "missing tag left files"; }
$F short "$O" >/dev/null 2>&1 && no "a short commit was taken" || ok
r=$($F pkg "$O" 2>/dev/null) && [ "$(cat "$O/pkg-3.0/f")" = tar ] && ok || no "tarball with its SHA-256: $r"
$F badsum "$O" >/dev/null 2>&1 && no "a tarball with the wrong SHA-256 was taken" || { [ ! -e "$O/badsum-3.0" ] && ok || no "bad sum left files"; }
$F two "$O" >/dev/null 2>&1 && no "a tarball with two top folders was taken" || ok
$F nosuch "$O" >/dev/null 2>&1 && no "a name with no line was taken" || ok
# the tag moved upstream after pinning: refused
$G -C "$U" tag -d 1.0 >/dev/null; $G -C "$U" tag -a 1.0 -m moved "$C2"
$F up "$O" >/dev/null 2>"$B/e" && no "a moved tag was taken" || { grep -q "lock pins $C1" "$B/e" && ok || no "moved tag: $(cat "$B/e")"; }
ls -A "$O" | grep -q '^\.fetch-' && no "a scratch folder was left" || ok
# the real lock: every git: line has a 40-digit commit and a .git or https URL
awk '!/^#/ && NF { print $3, $4 }' tools/third_party.lock | while read -r p u; do
    case "$p" in git:*) [ ${#p} -eq 44 ] && case "$u" in https://*) true ;; *) false ;; esac || { echo "FAIL: lock pin $p $u"; exit 1; } ;; esac
done && ok || no "the lock's git: lines"
# no SHA-256 pin on a forge-generated archive: those bytes are made on
# request and change (virglrenderer 1.3.0, 2026-12-23); pin such sources
# by commit (git:, or ovmf.lock's git directive)
gen=$(grep -hvE '^[[:space:]]*#' tools/third_party.lock tools/ovmf.lock | grep -E '/-/archive/|codeload\.github|/archive/refs/|/archive/[0-9a-f]{7,}' || true)
[ -z "$gen" ] && ok || no "a hash pin on a generated archive: $gen"
rm -rf "$B"
[ $bad -eq 0 ] && echo "PASS: fetch_pinned.sh: $n checks (git: pins, moved tag, tarball SHA-256, refusals)" || { echo "FAIL: fetch_pinned.sh: $bad of $n"; exit 1; }
