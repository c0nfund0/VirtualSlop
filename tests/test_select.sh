#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers-only: tools/test_changed.py tools/test_shard.py
# `make test-changed`'s selection (tools/test_changed.py): fake change lists
# against the real Makefile and test scripts, and the tests each must pick
# (or must not); CI's plan for a pull request (--ci-plan) and how
# tools/test_shard.py shares out a list (--tests, --shares-needed). No
# build, nothing else runs.
set -e
cd "$(dirname "$0")/.."
sel() { python3 tools/test_changed.py --dry-run --list --files "$@"; }
selo() { python3 tools/test_changed.py --dry-run --list "$@"; }   # selo --old PATH=FILE ... --files FILES
fail() { echo "FAIL: test-changed selection: $*"; exit 1; }
has() { echo "$1" | grep -qxF -- "$2" || fail "$3 did not select '$2'; got: $(echo "$1" | tr '\n' ' ')"; }
hasnt() { if echo "$1" | grep -qxF -- "$2"; then fail "$3 selected '$2'"; fi; }
N=0
check() { N=$((N + 1)); }

# a device: its guest test, its fuzz target, the every-file check; not others
S=$(sel src/dev/dev_ahci.c)
has "$S" ./tests/test_ahci.sh dev_ahci.c; has "$S" "./tests/test_fuzz_repro.sh ahci" dev_ahci.c
has "$S" ./tests/test_guest_mem.sh dev_ahci.c
hasnt "$S" ./tests/test_net_thread.sh dev_ahci.c; hasnt "$S" ./tests/test_bootdemo.sh dev_ahci.c; check
# its header is the same module
[ "$(sel src/dev/dev_ahci.h)" = "$S" ] || fail "dev_ahci.h and dev_ahci.c selected differently"; check
# the NAT: its unit tests and both fuzz targets that drive it; test_net.sh is
# outside make test, so only listed (and run with --extra)
S=$(sel src/net/net_user.c)
for t in ./tests/test_net_thread.sh ./tests/test_nat_persist.sh ./tests/test_nohost.sh "./tests/test_fuzz_repro.sh e1000e net"; do
    has "$S" "$t" net_user.c; done
hasnt "$S" ./tests/test_ahci.sh net_user.c; hasnt "$S" ./tests/test_net.sh net_user.c
has "$(python3 tools/test_changed.py --dry-run --list --extra --files src/net/net_user.c)" ./tests/test_net.sh "net_user.c --extra"; check
# a file everything is built on: the whole make test, in the Makefile's order
FULL=$(sed -n '/^test:/,/^$/p' Makefile | sed -n 's/^\t//p')
for f in src/core/base.c src/core/guest_mem.h Makefile tests/srcs.sh src/plat.h; do
    [ "$(sel $f)" = "$FULL" ] || fail "$f did not select the whole make test"; done; check
# docs: nothing
[ -z "$(sel README.md docs/index.html AGENTS.md)" ] || fail "docs selected tests"; check
# a test's own files run it; a shared test header runs the tests built on it
S=$(sel tests/test_vdi.c); has "$S" ./tests/test_vdi.sh test_vdi.c; has "$S" ./tests/test_vdi_chain.sh test_vdi.c
[ "$(echo "$S" | wc -l)" = 2 ] || fail "tests/test_vdi.c selected more than its two scripts"; check
S=$(sel tests/control_stub.h); has "$S" ./tests/test_control.sh control_stub.h; has "$S" ./tests/test_xhci.sh control_stub.h
has "$S" ./tests/test_bootdemo.sh "control_stub.h (smoke)"; check
# fuzz reproducers and seeds run their target only
[ "$(sel tests/fuzz/repro/ide-dma-empty-slave)" = "./tests/test_fuzz_repro.sh ide" ] || fail "an ide reproducer"
# (fuzz_pflash.c is also built by the Rust pilot's test, which runs its inputs on the Rust chip)
[ "$(sel tests/fuzz/fuzz_pflash.c)" = "./tests/test_fuzz_repro.sh pflash
./tests/test_rust_pflash.sh" ] || fail "fuzz_pflash.c"
# (the fuzz scripts against a given base: --old; the same file = no new target)
[ "$(selo --old tests/test_fuzz_repro.sh=tests/test_fuzz_repro.sh --files tests/test_fuzz_repro.sh)" = "./tests/test_fuzz_repro.sh" ] ||
    fail "the fuzz script itself: every target"; check
# a new fuzz target (here: as if hda had just been added): its harness, its
# seeds, its name in ALL and its case line or alternative in both scripts
# run that target only; a change to their shared parts runs every target
O=$(mktemp -d); trap 'rm -rf "$O"' EXIT
sed -e 's/ hda / /' -e 's/|hda|/|/' tests/test_fuzz_repro.sh >"$O/repro.sh"
sed -e 's/ hda / /' -e '/^    hda) /d' tests/fuzz/build.sh >"$O/build.sh"
! cmp -s "$O/repro.sh" tests/test_fuzz_repro.sh && ! cmp -s "$O/build.sh" tests/fuzz/build.sh || fail "could not take hda out of the scripts"
NEWT="--old tests/test_fuzz_repro.sh=$O/repro.sh --old tests/fuzz/build.sh=$O/build.sh"
# shellcheck disable=SC2086
[ "$(selo $NEWT --files tests/test_fuzz_repro.sh tests/fuzz/fuzz_hda.c tests/fuzz/corpus/hda/new-seed)" = "./tests/test_fuzz_repro.sh hda" ] ||
    fail "a new fuzz target ran more than itself: $(selo $NEWT --files tests/test_fuzz_repro.sh tests/fuzz/fuzz_hda.c)"
[ "$(sel tests/fuzz/corpus/hda/new-seed tests/fuzz/corpus/hda/other)" = "./tests/test_fuzz_repro.sh hda" ] || fail "seeds of one target"
sed 's/^CF="-std=gnu11 -O1/CF="-std=gnu11 -O2/' "$O/repro.sh" >"$O/repro2.sh"
[ "$(selo --old tests/test_fuzz_repro.sh="$O/repro2.sh" --files tests/test_fuzz_repro.sh)" = "./tests/test_fuzz_repro.sh" ] ||
    fail "a new target with a shared change did not run every target"
sed 's/^ALL="legacy /ALL="legacy gone /' tests/test_fuzz_repro.sh >"$O/repro3.sh"
[ "$(selo --old tests/test_fuzz_repro.sh="$O/repro3.sh" --files tests/test_fuzz_repro.sh)" = "./tests/test_fuzz_repro.sh" ] ||
    fail "a removed target did not run every target"; check
# a src file no test names: the smoke set
S=$(sel src/core/not_yet_tested.c)
for t in ./tests/test_bootdemo.sh ./tests/test_linux_boot.sh ./tests/test_control.sh; do has "$S" "$t" "an unnamed src file"; done; check
# the platform file: every guest test (a guest test is one that runs build/vslop)
S=$(sel src/vslop_kvm.c); has "$S" ./tests/test_usb.sh vslop_kvm.c; has "$S" ./tests/test_agent_linux.sh vslop_kvm.c
hasnt "$S" ./tests/test_e1000e.sh vslop_kvm.c; check
# a workflow file: the test that lints them, nothing else
[ "$(sel .github/workflows/fuzz.yml)" = ./tests/test_release_tool.sh ] || fail "a workflow file: $(sel .github/workflows/fuzz.yml)"
[ "$(sel .github/CODEOWNERS)" = ./tests/test_ci_policy.sh ] || fail ".github/CODEOWNERS: $(sel .github/CODEOWNERS)"; check
# the selector and its test select this test
has "$(sel tools/test_changed.py)" ./tests/test_select.sh test_changed.py; check
# every command of make test is known (a script that exists)
python3 -c '
import sys; sys.path.insert(0, "tools"); import test_changed as tc
bad = [c for c in tc.suite() if not tc.script_of(c)]
sys.exit("FAIL: test-changed: commands in make test with no script: %s" % bad if bad else 0)'; check
# CI's plan (--ci-plan): docs run nothing; a device its tests, test_net.sh
# with both cards, its fuzz target; a core file or the CI workflow the whole
# suite, every Windows program and every fuzz target
plan() { python3 tools/test_changed.py --ci-plan --files "$@"; }
pj() { python3 -c 'import json,sys; d=json.load(sys.stdin); v=d[sys.argv[1]]; print("\n".join(v) if isinstance(v, list) else v)' "$1"; }
P=$(plan README.md docs/CI_RUNNER.md)
[ "$(echo "$P" | pj mode)" = selected ] && [ -z "$(echo "$P" | pj tests)" ] && [ -z "$(echo "$P" | pj fuzz)" ] &&
    [ -z "$(echo "$P" | pj windows)" ] || fail "ci-plan for docs: $P"; check
P=$(plan src/dev/dev_virtio_net.c); T=$(echo "$P" | pj tests)
[ "$(echo "$P" | pj mode)" = selected ] || fail "ci-plan dev_virtio_net.c: not selected"
has "$T" ./tests/test_virtio_net.sh "ci-plan dev_virtio_net.c"; has "$T" ./tests/test_net.sh "ci-plan dev_virtio_net.c"
has "$T" "NET_MODEL=virtio ./tests/test_net.sh" "ci-plan dev_virtio_net.c"; hasnt "$T" ./tests/test_ahci.sh "ci-plan dev_virtio_net.c"
[ "$(echo "$P" | pj fuzz)" = virtio_net ] || fail "ci-plan dev_virtio_net.c fuzz: $(echo "$P" | pj fuzz)"; check
P=$(plan src/dev/dev_ahci.c); F=$(echo "$P" | pj fuzz)
has "$F" ahci "ci-plan dev_ahci.c fuzz"; has "$F" race_ahci "ci-plan dev_ahci.c fuzz"; check
[ "$(plan src/manager_win.c | pj windows)" = test_manager ] || fail "ci-plan manager_win.c: windows-native"; check
for f in src/core/machine.c .github/workflows/linux-tests.yml tools/test_shard.py; do
    P=$(plan $f)
    [ "$(echo "$P" | pj mode)" = full ] || fail "ci-plan $f: not full"
    [ "$(echo "$P" | pj tests)" = "$FULL" ] || fail "ci-plan $f: not the whole make test"
    [ "$(echo "$P" | pj windows | wc -l)" = 6 ] || fail "ci-plan $f: not every Windows program"
    has "$(echo "$P" | pj fuzz)" usbip "ci-plan $f fuzz"; done; check
[ "$(plan .github/workflows/fuzz.yml | pj mode)" = selected ] && has "$(plan .github/workflows/fuzz.yml | pj fuzz)" vnc "ci-plan fuzz.yml" ||
    fail "ci-plan fuzz.yml: every fuzz target, no tests"; check
# build.sh that only gained a target: that libFuzzer target; a shared change: all
# shellcheck disable=SC2086
P=$(python3 tools/test_changed.py --ci-plan $NEWT --files tests/fuzz/build.sh tests/test_fuzz_repro.sh tests/fuzz/fuzz_hda.c)
[ "$(echo "$P" | pj fuzz)" = hda ] && [ "$(echo "$P" | pj tests)" = "./tests/test_fuzz_repro.sh hda" ] || fail "ci-plan of a new target: $P"
sed 's/^CF="-g -O1/CF="-g -O2/' "$O/build.sh" >"$O/build2.sh"
has "$(python3 tools/test_changed.py --ci-plan --old tests/fuzz/build.sh="$O/build2.sh" --files tests/fuzz/build.sh | pj fuzz)" vnc \
    "ci-plan build.sh shared change"
has "$(python3 tools/test_changed.py --ci-plan --old tests/fuzz/build.sh=tests/fuzz/build.sh --files tests/fuzz/build.sh | pj fuzz)" vnc \
    "ci-plan build.sh unchanged base"; check
# test_shard.py on a list: how many shares, each command in exactly one
L=$(mktemp); trap 'rm -rf "$L" "$O"' EXIT
: >"$L"; [ "$(python3 tools/test_shard.py --shares-needed 4 --tests "$L")" = 0 ] || fail "shares for no tests"
printf '# a comment\n./tests/test_ahci.sh\n\n./tests/test_net.sh\n' >"$L"
[ "$(python3 tools/test_shard.py --shares-needed 4 --tests "$L")" = 1 ] || fail "shares for two tests"
echo "$FULL" >"$L"; [ "$(python3 tools/test_shard.py --shares-needed 4 --tests "$L")" = 4 ] || fail "shares for make test"
A=$(for k in 0 1 2; do python3 tools/test_shard.py $k 3 --tests "$L" --list | grep -v '^#'; done | sort)
[ "$A" = "$(echo "$FULL" | sort)" ] || fail "three shares of the list are not the list"; check
echo "PASS: test-changed selection: $N groups of checks"
