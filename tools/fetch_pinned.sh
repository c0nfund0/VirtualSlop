#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# fetch_pinned.sh NAME DIR - fetch NAME's source as tools/third_party.lock
# pins it and unpack it to DIR/NAME-VERSION/ (DIR is made; an old
# DIR/NAME-VERSION is replaced). Prints that path. Fails closed: nothing is
# left in DIR when the check fails.
#
# A lock line is "NAME VERSION PIN URL [TAG]", PIN one of:
#   SHA256    the file at URL (a release tarball, .tar.gz/.tar.xz/.tar.bz2)
#             must have this SHA-256.
#   git:SHA1  URL is a git repository; its tag TAG (default VERSION) must resolve to
#             exactly this commit, whose tree is used. For projects that
#             publish no release file of their own: a forge's generated
#             archive ("/-/archive/", "codeload") is made on request and
#             its bytes can change while its content does not (virglrenderer
#             1.3.0, 2026-12-23: same files, new SHA-256), so such a hash is
#             no pin. A commit id covers every file's content: git
#             computes each received object's id from its bytes.
#
# Used by tools/build_virgl_linux.sh, tools/build_mingw_virgl.sh,
# tools/fetch_virglrenderer.sh, tools/fetch_libtpms.sh,
# tools/build_mingw_tpm.sh, tools/release_tool.py; tests/test_fetch_pinned.sh.
set -e
[ $# -eq 2 ] || { echo "usage: fetch_pinned.sh NAME DIR" >&2; exit 2; }
NAME=$1
DIR=$2
LOCK=${VSLOP_LOCK:-$(cd "$(dirname "$0")" && pwd)/third_party.lock}
line=$(awk -v n="$NAME" '$1 == n { print; exit }' "$LOCK")
[ -n "$line" ] || { echo "fetch_pinned: no $NAME line in $LOCK" >&2; exit 1; }
set -- $line
VER=$2 PIN=$3 URL=$4 TAG=${5:-$2}
[ -n "$URL" ] || { echo "fetch_pinned: $NAME's line in $LOCK has no URL" >&2; exit 1; }
case "$VER" in *[!A-Za-z0-9._+-]*|"") echo "fetch_pinned: $NAME: bad version '$VER'" >&2; exit 1 ;; esac
case "$TAG" in *[!A-Za-z0-9._+-]*|"") echo "fetch_pinned: $NAME: bad tag '$TAG'" >&2; exit 1 ;; esac
mkdir -p "$DIR"
OUT=$DIR/$NAME-$VER
TMP=$DIR/.fetch-$NAME.$$
rm -rf "$OUT" "$TMP"
trap 'rm -rf "$TMP"' EXIT
mkdir "$TMP"
case "$PIN" in
git:*)
    want=${PIN#git:}
    case "$want" in *[!0-9a-f]*) echo "fetch_pinned: $NAME: bad commit '$want'" >&2; exit 1 ;; esac
    [ ${#want} -eq 40 ] || { echo "fetch_pinned: $NAME: the commit must be 40 hex digits" >&2; exit 1; }
    git init -q "$TMP/repo"
    # the tag, shallow; then the commit it names must be the pinned one
    # (fetch.fsckObjects: each received object is also checked for being
    # well formed; its id is always computed from its bytes while indexing)
    git -C "$TMP/repo" -c protocol.version=2 -c fetch.fsckObjects=true fetch -q --depth 1 --no-tags "$URL" "refs/tags/$TAG" ||
        { echo "fetch_pinned: $NAME: fetching tag $TAG from $URL failed" >&2; exit 1; }
    got=$(git -C "$TMP/repo" rev-parse --verify 'FETCH_HEAD^{commit}')
    [ "$got" = "$want" ] ||
        { echo "fetch_pinned: $NAME $VER: tag $TAG is commit $got, the lock pins $want; refused" >&2; exit 1; }
    mkdir "$TMP/tree"
    git -C "$TMP/repo" archive --format=tar "$want" | tar -xf - -C "$TMP/tree"
    mv "$TMP/tree" "$OUT"
    ;;
*)
    case "$PIN" in *[!0-9a-f]*) echo "fetch_pinned: $NAME: bad SHA-256 '$PIN'" >&2; exit 1 ;; esac
    [ ${#PIN} -eq 64 ] || { echo "fetch_pinned: $NAME: the SHA-256 must be 64 hex digits" >&2; exit 1; }
    f=$TMP/src
    curl -fsSL --retry 4 --retry-all-errors --connect-timeout 30 -o "$f" "$URL"
    echo "$PIN  $f" | sha256sum -c - >/dev/null 2>&1 ||
        { echo "fetch_pinned: $NAME $VER: SHA-256 of the download does not match $LOCK; refused" >&2; exit 1; }
    mkdir "$TMP/x"
    tar -xf "$f" -C "$TMP/x"
    # one top folder (as every release tarball has), its contents become OUT
    n=$(ls -A "$TMP/x" | wc -l)
    [ "$n" -eq 1 ] && [ -d "$TMP/x/$(ls -A "$TMP/x")" ] ||
        { echo "fetch_pinned: $NAME: the archive does not hold one folder" >&2; exit 1; }
    mv "$TMP/x/$(ls -A "$TMP/x")" "$OUT"
    ;;
esac
echo "$OUT"
