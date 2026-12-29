#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# fetch-vdd.sh OUTDIR - the Virtual Display Driver release the HCS guest
# tools bundle (VirtualDrivers/Virtual-Display-Driver, MIT; GPUP_PLAN 5.18),
# checked against the pinned SHA-256, unpacked flat into OUTDIR with its
# MIT notice as LICENSE-VirtualDisplayDriver.txt. Nothing is run.
set -eu
out=${1:?usage: fetch-vdd.sh OUTDIR}
tag=26.12.3
zip=VirtualDisplayDriver-x64.Driver.Only.zip
sum=9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066
lic_commit_url=https://raw.githubusercontent.com/VirtualDrivers/Virtual-Display-Driver/$tag/LICENSE
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/$zip" "https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/$tag/$zip"
echo "$sum  $tmp/$zip" | sha256sum -c -
curl -fsSL -o "$tmp/LICENSE" "$lic_commit_url"
mkdir -p "$out"
unzip -j -o -q "$tmp/$zip" -d "$out"
cp "$tmp/LICENSE" "$out/LICENSE-VirtualDisplayDriver.txt"
ls -l "$out"
