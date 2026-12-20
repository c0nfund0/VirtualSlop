#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: .github/workflows/release-build.yml (the package step)
#
# Runs the workflow's own Package shell - extracted from the YAML, so the
# test cannot drift from it - against fake rel-* artifacts, twice, and
# checks the archives: vslop-tools.iso beside the programs in both Windows
# ZIPs and the Linux tarball, with the same bytes (one SHA-256) as the
# standalone dist/vslop-tools-$L.iso; SHA256SUMS complete; the archives
# reproducible (two runs, identical bytes). Offline -guest-tools: a vslop
# binary unpacked from the archive finds the ISO next to itself (and a
# missing one is the known error).
#
# The scratch is unique per run (a PID suffix) and deliberately contains a
# space, so every path below is quoted - including the cleanup trap - and
# this test validates the checkout path with spaces.
set -e
cd "$(dirname "$0")/.."
R=$(pwd)
B="$R/build/release package test.$$"
trap 'rm -rf "$B"' EXIT
rm -rf "$B"
mkdir -p "$B/dl/rel-linux/licences" "$B/dl/rel-windows-mingw" "$B/dl/rel-windows-msvc" "$B/run"
fail() { echo "FAIL: release package: $*"; exit 1; }

# the workflow parses as YAML, and its Package step's run block is what we run
python3 - "$B" <<'EOF' || fail "cannot read the workflow's Package step"
import sys, yaml
d = yaml.safe_load(open('.github/workflows/release-build.yml'))
steps = d['jobs']['package']['steps']
run = [s for s in steps if s.get('name') == 'Package'][0]['run']
open(sys.argv[1] + '/package.sh', 'w').write(run)
print("package step: %d lines" % run.count('\n'))
EOF

# fake artifacts (the linux job's, as the artifacts would hold them)
head -c 300000 /dev/urandom >"$B/dl/rel-linux/vslop-tools.iso"
printf 'linux vslop\n' >"$B/dl/rel-linux/vslop"
printf 'agent\n' >"$B/dl/rel-linux/vslop-agent"
printf 'bench\n' >"$B/dl/rel-linux/vslbench.img"
printf 'libtpms licence\n' >"$B/dl/rel-linux/licences/libtpms-0.10.3.txt"
printf 'MZ mingw vslop\n' >"$B/dl/rel-windows-mingw/vslop.exe"
printf 'MZ mingw manager\n' >"$B/dl/rel-windows-mingw/vslop-manager.exe"
printf 'MZ mingw agent\n' >"$B/dl/rel-windows-mingw/vslop-agent.exe"
printf 'MZ msvc vslop\n' >"$B/dl/rel-windows-msvc/vslop.exe"
printf 'MZ msvc manager\n' >"$B/dl/rel-windows-msvc/vslop-manager.exe"
ISO_H=$(sha256sum "$B/dl/rel-linux/vslop-tools.iso" | cut -d' ' -f1)

# the run dir: the repo's files the step reads, symlinked; git works from inside build/
cd "$B/run"
ln -s "$R/README.md" "$R/LICENSE" "$R/CHANGELOG.md" "$R/tests" "$R/src" "$R/tools" .
ln -s "$B/dl" dl

pack() {   # pack OUTDIR: run the extracted Package shell in a fresh dir (path may contain spaces)
    rm -rf "$1"; mkdir -p "$1"
    (cd "$1" && ln -s "$R/README.md" "$R/LICENSE" "$R/CHANGELOG.md" "$R/tests" "$R/src" "$R/tools" . && ln -s "$B/dl" dl \
        && L=dev V_LINUX=t V_MSVC=t sh "$B/package.sh" >/dev/null)
}
pack "$B/run1"
pack "$B/run2"
cd "$B"
for f in vslop-dev-windows-x64.zip vslop-dev-windows-x64-msvc.zip vslop-dev-linux-x86_64.tar.gz vslop-tools-dev.iso SHA256SUMS; do
    [ -f "run1/dist/$f" ] || fail "dist lacks $f"
done
(cd run1/dist && sha256sum -c SHA256SUMS >/dev/null) || fail "SHA256SUMS does not verify"
[ "$(sha256sum run1/dist/vslop-tools-dev.iso | cut -d' ' -f1)" = "$ISO_H" ] || fail "the standalone ISO is not the built one"
# reproducible: same commit, same bytes
for f in vslop-dev-windows-x64.zip vslop-dev-windows-x64-msvc.zip vslop-dev-linux-x86_64.tar.gz vslop-tools-dev.iso SHA256SUMS; do
    cmp -s "run1/dist/$f" "run2/dist/$f" || fail "not reproducible: $f"
done
# the bundled ISO is in each archive, next to the programs, with the same hash
for z in run1/dist/vslop-dev-windows-x64.zip run1/dist/vslop-dev-windows-x64-msvc.zip; do
    unzip -l "$z" | grep -qE "/vslop-tools\.iso$" || fail "$z has no vslop-tools.iso in its folder"
    unzip -l "$z" | grep -q "vslop.exe" || fail "$z has no vslop.exe"
    rm -rf x; mkdir x; (cd x && unzip -q "../$z")
    d=$(ls x)
    [ -f "x/$d/vslop-tools.iso" ] && [ -f "x/$d/vslop.exe" ] || fail "$z: the ISO is not beside vslop.exe"
    [ "$(sha256sum "x/$d/vslop-tools.iso" | cut -d' ' -f1)" = "$ISO_H" ] || fail "$z: the bundled ISO differs from the standalone one"
done
tar -tzf run1/dist/vslop-dev-linux-x86_64.tar.gz | grep -qE "^vslop-dev-linux-x86_64/vslop-tools\.iso$" || fail "the tarball lacks vslop-tools.iso"
tar -tzf run1/dist/vslop-dev-linux-x86_64.tar.gz | grep -qE "^vslop-dev-linux-x86_64/vslop$" || fail "the tarball lacks vslop"
rm -rf x; mkdir x; (cd x && tar -xzf "../run1/dist/vslop-dev-linux-x86_64.tar.gz")
[ "$(sha256sum "x/vslop-dev-linux-x86_64/vslop-tools.iso" | cut -d' ' -f1)" = "$ISO_H" ] || fail "the tarball's ISO differs"

# offline -guest-tools: a vslop unpacked from the archive finds the disc next to itself
if [ -x "$R/build/vslop" ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    cp "$R/build/vslop" x/vslop-dev-linux-x86_64/
    cp "$R/tests/bootdemo.img" x/vslop-dev-linux-x86_64/
    (cd x/vslop-dev-linux-x86_64 && ./vslop -fda bootdemo.img -guest-tools -timeout 2 </dev/null >boot.log 2>&1) \
        || { cat x/vslop-dev-linux-x86_64/boot.log; fail "vslop -guest-tools from the unpacked archive"; }
    grep -q "cannot open the guest tools disc" x/vslop-dev-linux-x86_64/boot.log && fail "the bundled ISO was not found next to vslop"
    mv x/vslop-dev-linux-x86_64/vslop-tools.iso x/vslop-dev-linux-x86_64/gone.iso
    : >x/vslop-dev-linux-x86_64/boot2.log
    (cd x/vslop-dev-linux-x86_64 && ./vslop -fda bootdemo.img -guest-tools -timeout 2 </dev/null >boot2.log 2>&1) && fail "a missing tools ISO did not fail"
    grep -q "cannot open the guest tools disc" x/vslop-dev-linux-x86_64/boot2.log || fail "the missing-ISO message changed"
    att=", and a vslop unpacked from the archive attaches -guest-tools offline from it (missing: the known error)"
else
    att=""
fi
echo "PASS: release package: the Package step bundles vslop-tools.iso beside the programs in both Windows ZIPs and the Linux tarball, one SHA-256 with the standalone ISO, SHA256SUMS verifies, two runs byte-identical (scratch: unique, with a space, all paths quoted)$att"
