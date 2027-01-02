#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tests/tidy.sh tests/tidy.py
# What a passed test deletes (tests/tidy.sh, tests/tidy.py): on made-up
# files in a new folder under /tmp, never in the checkout. Images, saved
# states and Wine prefixes go, all else stays; nothing after a failure;
# links are not followed; ".", "..", empty names and paths elsewhere are
# refused before anything is deleted.
set -e
cd "$(dirname "$0")/.."
ROOT=$(pwd)
T=$(mktemp -d /tmp/vslop-tidy.XXXXXX)
trap 'rm -rf "${T:?}"' EXIT
fail() { echo "FAIL: tidy: $*"; exit 1; }
n=0
there() { for f in "$@"; do [ -e "$f" ] || [ -L "$f" ] || fail "$f is gone ($what)"; n=$((n + 1)); done; }
gone() { for f in "$@"; do if [ -e "$f" ] || [ -L "$f" ]; then fail "$f is still there ($what)"; fi; n=$((n + 1)); done; }

mkdir "$T/repo" "$T/outside"
cd "$T/repo"
mkdir tests
cp "$ROOT/tests/tidy.sh" "$ROOT/tests/tidy.py" tests/
fill() {
    rm -rf "${T:?}/repo/build" "${T:?}/outside"
    mkdir -p "$T/outside/pre/drive_c" build/a/sub build/a/wp/drive_c/windows build/a/wp/dosdevices build/b "build/a/half/drive_c"
    touch "$T/outside/x.img" "$T/outside/pre/system.reg" "$T/outside/pre/drive_c/f" x.img build/top.img build/b/b.img
    touch build/a/d.snap build/a/d.img build/a/d.VHDX "build/a/sub/with space.vdi" build/a/sub/s.state build/a/prog build/a/log.txt build/a/tools.iso
    touch build/a/wp/system.reg build/a/wp/drive_c/windows/f build/a/half/drive_c/keep
    ln -s "$T/outside" build/a/wp/dosdevices/z:
    ln -s "$T/outside" build/a/linkdir
    ln -s "$T/outside/x.img" build/a/link.img
    ln -s "$T/outside/pre" build/a/linkprefix
    ln -s ../b build/a/up
    ln -s a build/link
}
outside() { there "$T/outside/x.img" "$T/outside/pre/system.reg" "$T/outside/pre/drive_c/f" x.img build/top.img build/b/b.img; }
all() { there build/a/d.snap build/a/d.img build/a/d.VHDX "build/a/sub/with space.vdi" build/a/sub/s.state build/a/wp/drive_c/windows/f build/a/link.img; }
tidied() {
    gone build/a/d.snap build/a/d.img build/a/d.VHDX "build/a/sub/with space.vdi" build/a/sub/s.state build/a/wp build/a/link.img
    there build/a/prog build/a/log.txt build/a/tools.iso build/a/half/drive_c/keep build/a/linkdir build/a/linkprefix build/a/up
}

what="tidy.py"
fill; python3 tests/tidy.py build/a build/none; tidied; outside
for bad in "" . .. / build build/ build/. build/.. build/../build/a build/a/sub build/a/ ./build/a "$T/repo/build/a" \
           ../outside build//a build/.hidden build/link 'build/a
'; do
    what="the name '$bad'"
    fill
    if python3 tests/tidy.py build/a "$bad" 2>err; then fail "not refused: $what"; fi
    grep -q '^tidy: refused' err || { cat err; fail "no reason given: $what"; }
    all; outside
done
what="build is a link"
fill; mv build real; ln -s real build
if python3 tests/tidy.py build/a 2>/dev/null; then fail "not refused: $what"; fi
all; rm build; rm -rf real

# a test script with a trap of its own, run from another folder
cat >tests/test_x.sh <<'X'
#!/bin/sh
set -e
cd "$(dirname "$0")/.."
TIDY="build/a build/none"; . tests/tidy.sh
[ -z "${VSLOP_TIDY+x}" ] || exit 9
trap 'echo trap >>trap.log' EXIT
[ -f build/a/d.img ] || exit 8
echo "PASS: x$1"
exit ${RC:-0}
X
chmod +x tests/test_x.sh
run() { rm -f trap.log; rc=0; (cd /; "$@" "$T/repo/tests/test_x.sh" " arg") >out 2>&1 || rc=$?; }
what="a test that passes"
fill; run env; [ $rc = 0 ] || { cat out; fail "$what ends with $rc"; }
[ "$(cat out trap.log)" = "PASS: x arg
trap" ] || { cat out trap.log; fail "$what: run once, with its argument and trap"; }
tidied; outside
what="a test that fails"
fill; run env RC=3; [ $rc = 3 ] || fail "$what ends with $rc"
all; outside
what="VSLOP_TEST_KEEP=1"
fill; run env VSLOP_TEST_KEEP=1; [ $rc = 0 ] || fail "$what ends with $rc"
all; outside
what="a test run by another test"
fill; run env VSLOP_TIDY=test_other.sh; [ $rc = 0 ] || fail "$what ends with $rc"
tidied; outside
cd "$ROOT"
echo "PASS: tidy: $n files checked: a passed test's images and Wine prefixes go, all else stays"
