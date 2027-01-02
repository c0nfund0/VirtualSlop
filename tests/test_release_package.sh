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
mkdir -p "$B/dl/rel-linux/licences" "$B/dl/rel-windows-mingw" "$B/dl/rel-windows-msvc"
fail() { echo "FAIL: release package: $*"; exit 1; }

# Extract the literal run block so the test exercises the workflow's shell.
awk '
    /^      - name: Package$/ { package = 1 }
    package && /^        run: \|$/ { shell = 1; next }
    shell && /^          / { print substr($0, 11); next }
    shell && /^$/ { print; next }
    shell { exit }
' .github/workflows/release-build.yml >"$B/package.sh"
[ -s "$B/package.sh" ] || fail "cannot read the workflow's Package step"

# fake artifacts (the linux job's, as the artifacts would hold them)
head -c 300000 /dev/urandom >"$B/dl/rel-linux/vslop-tools.iso"
printf 'linux vslop\n' >"$B/dl/rel-linux/vslop"
printf 'linux manager\n' >"$B/dl/rel-linux/vslop-manager"
printf 'bench\n' >"$B/dl/rel-linux/vslbench64.iso"
printf 'libtpms licence\n' >"$B/dl/rel-linux/licences/libtpms-0.10.3.txt"
printf 'MZ mingw vslop\n' >"$B/dl/rel-windows-mingw/vslop.exe"
printf 'MZ mingw manager\n' >"$B/dl/rel-windows-mingw/vslop-manager.exe"
printf 'MZ msvc vslop\n' >"$B/dl/rel-windows-msvc/vslop.exe"
printf 'MZ msvc manager\n' >"$B/dl/rel-windows-msvc/vslop-manager.exe"
ISO_H=$(sha256sum "$B/dl/rel-linux/vslop-tools.iso" | cut -d' ' -f1)

OVMF_FILES="OVMF.fd OVMF_CODE.fd OVMF_VARS.fd OVMF_VARS_4M.ms.fd"
mkdir -p "$B/dl/rel-ovmf" "$B/tools"
# the workspace root holds the workflow's own (trusted) ref: only the tools
# the Package step runs come from it; everything read as data comes from
# src-ref/, the inputs.ref checkout (CodeQL poisonable-step fix)
cp "$R/tools/ovmf_lock.py" "$R/tools/release_tool.py" "$B/tools/"
ln -s "$R/tools/release" "$B/tools/release"
if [ -n "${OVMF_DIR:-}" ]; then
    for f in $OVMF_FILES NOTICE-ovmf.txt BUILD-INFO.txt OVMF-SHA256SUMS; do
        cp "$OVMF_DIR/$f" "$B/dl/rel-ovmf/"
    done
else
    # Keep the real verifier in the package step and pin the fixture bytes
    # in the src-ref copy of the lock (src-ref/tools/ovmf.lock), which the
    # package step copies over the root's.
    : >"$B/ovmf-lock-fragment"
    for f in $OVMF_FILES; do
        printf 'fixture for %s\n' "$f" >"$B/dl/rel-ovmf/$f"
        hash=$(sha256sum "$B/dl/rel-ovmf/$f" | cut -d' ' -f1)
        case "$f" in
            OVMF_VARS*) printf 'artifact %s %s\n' "$f" "$hash" >>"$B/ovmf-lock-fragment" ;;
        esac
    done
    printf 'firmware build info\n' >"$B/dl/rel-ovmf/BUILD-INFO.txt"
    cp "$R/tools/release/NOTICE-ovmf.txt" "$B/dl/rel-ovmf/"
    (cd "$B/dl/rel-ovmf" && sha256sum -- $OVMF_FILES NOTICE-ovmf.txt BUILD-INFO.txt >OVMF-SHA256SUMS)
fi

pack() {
    mkdir -p "$1"
    (cd "$1" &&
        git clone -q --no-hardlinks "$R" src-ref &&
        [ -z "${OVMF_DIR:-}" ] && sed -i '/^artifact /d' src-ref/tools/ovmf.lock && cat "$B/ovmf-lock-fragment" >>src-ref/tools/ovmf.lock || true
        ln -s "$B/dl" dl && ln -s "$B/tools" tools &&
        L=0.4.1 V_LINUX=t V_MSVC=t bash "$B/package.sh" >/dev/null)
}
pack "$B/run1"
pack "$B/run2"
cd "$B"
for f in vslop-0.4.1-windows-x64.zip vslop-0.4.1-windows-x64-msvc.zip vslop-0.4.1-linux-x86_64.tar.gz vslop-tools-0.4.1.iso $OVMF_FILES OVMF-BUILD-INFO.txt NOTICE-ovmf.txt SHA256SUMS; do
    [ -f "run1/dist/$f" ] || fail "dist lacks $f"
done
[ -z "$(find run1/dist -mindepth 1 ! -type f -print)" ] || fail "release assets must be flat regular files"
for f in $OVMF_FILES; do
    cmp -s "run1/dist/$f" "dl/rel-ovmf/$f" || fail "wrong standalone firmware: $f"
done
cmp -s run1/dist/NOTICE-ovmf.txt dl/rel-ovmf/NOTICE-ovmf.txt || fail "wrong standalone firmware notice"
cmp -s run1/dist/OVMF-BUILD-INFO.txt dl/rel-ovmf/BUILD-INFO.txt || fail "wrong firmware build info"
(cd run1/dist && sha256sum -c SHA256SUMS >/dev/null) || fail "SHA256SUMS does not verify"
[ "$(sha256sum run1/dist/vslop-tools-0.4.1.iso | cut -d' ' -f1)" = "$ISO_H" ] || fail "the standalone ISO is not the built one"
# reproducible: same commit, same bytes
for f in vslop-0.4.1-windows-x64.zip vslop-0.4.1-windows-x64-msvc.zip vslop-0.4.1-linux-x86_64.tar.gz vslop-tools-0.4.1.iso $OVMF_FILES OVMF-BUILD-INFO.txt NOTICE-ovmf.txt SHA256SUMS; do
    cmp -s "run1/dist/$f" "run2/dist/$f" || fail "not reproducible: $f"
done
# the bundled ISO is in each archive, next to the programs, with the same hash
for z in run1/dist/vslop-0.4.1-windows-x64.zip run1/dist/vslop-0.4.1-windows-x64-msvc.zip; do
    rm -rf x; mkdir x; (cd x && unzip -q "../$z")
    d=$(basename "$z" .zip)
    for f in $OVMF_FILES; do
        cmp -s "x/$d/$f" "run1/dist/$f" || fail "$z: firmware differs: $f"
    done
    cmp -s "x/$d/NOTICE-ovmf.txt" "run1/dist/NOTICE-ovmf.txt" || fail "$z: incorrect notice"
    [ -f "x/$d/vslbench64.iso" ] && [ ! -e "x/$d/vslbench.img" ] || fail "$z: not the 64-bit benchmark disc"
    [ -f "x/$d/vslop-tools.iso" ] && [ -f "x/$d/vslop.exe" ] || fail "$z: the ISO is not beside vslop.exe"
    [ "$(sha256sum "x/$d/vslop-tools.iso" | cut -d' ' -f1)" = "$ISO_H" ] || fail "$z: the bundled ISO differs from the standalone one"
    # the guest's programs are on the disc only
    [ -z "$(find x -name 'vslop-agent*' -o -name 'vslop-screen*' -o -name 'vslop-vdd*')" ] || fail "$z: a guest program beside vslop.exe"
done
rm -rf x; mkdir x; (cd x && tar -xzf "../run1/dist/vslop-0.4.1-linux-x86_64.tar.gz")
[ -x "x/vslop-0.4.1-linux-x86_64/vslop" ] || fail "the tarball lacks an executable vslop"
[ -x "x/vslop-0.4.1-linux-x86_64/vslop-manager" ] || fail "the tarball lacks an executable vslop-manager"
[ "$(sha256sum "x/vslop-0.4.1-linux-x86_64/vslop-tools.iso" | cut -d' ' -f1)" = "$ISO_H" ] || fail "the tarball's ISO differs"
[ -z "$(find x -name 'vslop-agent*')" ] || fail "the tarball has the guest agent beside vslop"

for f in $OVMF_FILES; do
    cmp -s "x/vslop-0.4.1-linux-x86_64/firmware/$f" "run1/dist/$f" || fail "the tarball's firmware differs: $f"
done
cmp -s "x/vslop-0.4.1-linux-x86_64/NOTICE-ovmf.txt" "run1/dist/NOTICE-ovmf.txt" || fail "the tarball lacks the OVMF notice"

# offline -guest-tools: a vslop unpacked from the archive finds the disc next to itself
if [ -x "$R/build/vslop" ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    cp "$R/build/vslop" x/vslop-0.4.1-linux-x86_64/
    cp "$R/tests/bootdemo.img" x/vslop-0.4.1-linux-x86_64/
    (cd x/vslop-0.4.1-linux-x86_64 && ./vslop -fda bootdemo.img -guest-tools -timeout 2 </dev/null >boot.log 2>&1) \
        || { cat x/vslop-0.4.1-linux-x86_64/boot.log; fail "vslop -guest-tools from the unpacked archive"; }
    grep -q "cannot open the guest tools disc" x/vslop-0.4.1-linux-x86_64/boot.log && fail "the bundled ISO was not found next to vslop"
    mv x/vslop-0.4.1-linux-x86_64/vslop-tools.iso x/vslop-0.4.1-linux-x86_64/gone.iso
    : >x/vslop-0.4.1-linux-x86_64/boot2.log
    (cd x/vslop-0.4.1-linux-x86_64 && ./vslop -fda bootdemo.img -guest-tools -timeout 2 </dev/null >boot2.log 2>&1) && fail "a missing tools ISO did not fail"
    grep -q "cannot open the guest tools disc" x/vslop-0.4.1-linux-x86_64/boot2.log || fail "the missing-ISO message changed"
    att=", and a vslop unpacked from the archive attaches -guest-tools offline from it (missing: the known error)"
else
    att=""
fi
printf 'changed after build\n' >>"$B/dl/rel-ovmf/OVMF_CODE.fd"
if pack "$B/tampered" >"$B/tampered.log" 2>&1; then
    fail "packaging accepted modified firmware"
fi
echo "PASS: release package: the Package step bundles vslop-tools.iso beside the programs in both Windows ZIPs and the Linux tarball, and matching OVMF firmware. Standalone files match and checksums verify. Both runs produce identical assets$att"
