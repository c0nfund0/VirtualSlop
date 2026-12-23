#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# src/host/win_resident.h under Wine: the program's image locked in memory
# (it runs on when its drive goes away) and a crash noted in
# %LOCALAPPDATA%\vslop\crash.log.
set -u
cd "$(dirname "$0")/.."
CC=${MINGW_CC:-x86_64-w64-mingw32-gcc}
command -v "$CC" >/dev/null && command -v wine >/dev/null || { echo "SKIP: win_resident (needs $CC and wine)"; exit 0; }
B=build/win-resident-test
rm -rf "$B"; mkdir -p "$B"
"$CC" -O2 -Wall -Wextra -Werror -o "$B/t.exe" tests/test_win_resident.c || { echo "FAIL: win_resident: build"; exit 1; }
export WINEDEBUG=-all
fails=0
out=$(wine "$B/t.exe" lock 2>/dev/null | tr -d '\r')
[ "$out" = "locked 1" ] || { echo "FAIL: the image is not locked: $out"; fails=$((fails+1)); }
LAD=$(wine cmd /c 'echo %LOCALAPPDATA%' 2>/dev/null | tr -d '\r')
LOG=$(winepath -u "$LAD\\vslop\\crash.log" 2>/dev/null)
[ -n "$LOG" ] || { echo "FAIL: no LOCALAPPDATA under wine"; exit 1; }
before=$(grep -c 'test-resident' "$LOG" 2>/dev/null || true)
wine "$B/t.exe" crash >/dev/null 2>&1
after=$(grep -c 'test-resident' "$LOG" 2>/dev/null || true)
line=$(grep 'test-resident' "$LOG" 2>/dev/null | tail -1)
[ "${after:-0}" -eq $(( ${before:-0} + 1 )) ] || { echo "FAIL: no crash line in $LOG"; fails=$((fails+1)); }
echo "$line" | grep -Eq '^20[0-9]{2}-[0-9]{2}-[0-9]{2} [0-9:]{8} test-resident: exception 0xC0000005 at t\.exe\+0x[0-9A-F]+' ||
    { echo "FAIL: crash line: $line"; fails=$((fails+1)); }
# leave the user's log as it was before the test's own lines
[ -f "$LOG" ] && { grep -v 'test-resident' "$LOG" > "$LOG.tmp"; mv "$LOG.tmp" "$LOG"; [ -s "$LOG" ] || rm -f "$LOG"; }
[ $fails -eq 0 ] && echo "PASS: win_resident: image locked, crash noted ($line)" || { echo "FAIL: win_resident: $fails"; exit 1; }
