#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/vslop_kvm.c
# -timeout must end a run even when CPU 0's loop never gets back to the
# check in host_poll() (2026-12-19: a test guest ran 27 minutes past its
# -timeout 90). VSLOP_DEBUG=hangtest keeps CPU 0 stuck for good with the
# device lock held; the watchdog thread must report where the loop is and
# end vslop with exit code 3 about 10 s after the timeout. Then the plain
# run: a guest that never finishes stops at -timeout with exit code 1,
# and VSLOP_DEBUG=loop prints the watchdog's line once a second. Needs
# /dev/kvm.
set -e
cd "$(dirname "$0")/.."
if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then echo "SKIP: -timeout watchdog (needs /dev/kvm)"; exit 0; fi
make -s build/vslop
L=build/test-timeout-watchdog.log
fail() { cat "$L"; echo "FAIL: $1"; exit 1; }

t0=$(date +%s)
rc=0
VSLOP_DEBUG=hangtest timeout -k 5 60 build/vslop -fda tests/bootdemo.img -timeout 2 -expect 'never shown' </dev/null >"$L" 2>&1 || rc=$?
t=$(( $(date +%s) - t0 ))
[ $rc -eq 3 ] || fail "a stuck loop: exit code $rc, expected 3 from the watchdog"
[ $t -le 20 ] || fail "a stuck loop ended after $t s (timeout 2 s + 10 s)"
grep -q 'did not stop at the timeout (watchdog); waking CPU 0' "$L" || fail "no first watchdog report"
grep -q 'still did not stop (watchdog); ending vslop' "$L" || fail "no final watchdog report"
grep -q 'CPU 0 in machine_poll' "$L" || fail "the report does not say where CPU 0 is"
echo "PASS: -timeout watchdog: a stuck CPU 0 loop is reported and ended (exit 3 after $t s)"

rc=0
VSLOP_DEBUG=loop timeout -k 5 60 build/vslop -fda tests/bootdemo.img -timeout 3 -expect 'never shown' </dev/null >"$L" 2>&1 || rc=$?
[ $rc -eq 1 ] || fail "a run that never finishes: exit code $rc, expected 1 at the timeout"
grep -q 'stopped at the 3 s timeout' "$L" || fail "no timeout message"
grep -q 'VSLOP_DEBUG=loop: .* run; CPU 0 in ' "$L" || fail "VSLOP_DEBUG=loop printed nothing"
grep -q 'watchdog' "$L" && fail "the watchdog spoke up in a run that stopped at its timeout"
echo "PASS: -timeout: a run that never finishes stops at the timeout, watchdog quiet"
