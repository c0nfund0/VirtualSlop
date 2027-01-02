#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Downloads the pinned CodeQL CLI bundle (github/codeql-action's release)
# into build/third_party/codeql/ so tools/codeql_gate.sh --local can analyse a
# checkout without waiting for GitHub's code scanning. Two pinned hashes
# in tools/third_party.lock: the bundle's own upstream-published checksum file
# and our recorded SHA-256 of both downloads; a mismatch is refused.
#
#   tools/fetch_codeql.sh            fetch + verify + unpack
# To move to a new CLI version, delete build/third_party/codeql first and
# update the two lines in tools/third_party.lock in their own commit.
set -e
cd "$(dirname "$0")/.."
LOCK=$(pwd)/tools/third_party.lock
W=$(pwd)/build/third_party/codeql-dl

lock() { awk -v n="$1" -v f="$2" '$1 == n { print $f }' "$LOCK"; }
VER=$(lock codeql-bundle 2)
URL=$(lock codeql-bundle 4)
SHA=$(lock codeql-bundle 3)
CS_URL=$(lock codeql-bundle-checksum 4)
CS_SHA=$(lock codeql-bundle-checksum 3)
[ -n "$VER" ] || { echo "no codeql-bundle line in $LOCK" >&2; exit 1; }

mkdir -p "$W"
cd "$W"
if [ ! -s codeql-bundle-linux64.tar.gz ]; then
    curl -fsSL -o codeql-bundle-linux64.tar.gz "$URL"
    curl -fsSL -o codeql-bundle-linux64.tar.gz.checksum.txt "$CS_URL"
fi
echo "$SHA  codeql-bundle-linux64.tar.gz" | sha256sum -c - ||
    { echo "SHA-256 mismatch for the CodeQL bundle $VER (expected $SHA); refusing" >&2; exit 1; }
echo "$CS_SHA  codeql-bundle-linux64.tar.gz.checksum.txt" | sha256sum -c - ||
    { echo "SHA-256 mismatch for the bundle's checksum file; refusing" >&2; exit 1; }
# and against the upstream-published checksum itself
sha256sum -c codeql-bundle-linux64.tar.gz.checksum.txt ||
    { echo "the bundle does not match its upstream checksum; refusing" >&2; exit 1; }

DEST=$(pwd)/../codeql
rm -rf "$DEST"
mkdir -p "$DEST"
tar xzf codeql-bundle-linux64.tar.gz -C "$DEST" --strip-components=1
# unpacked: the archive is not needed again (about as large as what it held)
rm -f codeql-bundle-linux64.tar.gz codeql-bundle-linux64.tar.gz.checksum.txt
chmod +x "$DEST/codeql" "$DEST"/tools/*/codeql 2>/dev/null || true
"$DEST/codeql" version
echo "CodeQL CLI $VER in $DEST (use: tools/codeql_gate.sh --local)"
