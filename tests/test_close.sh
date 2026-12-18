#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The window's close button: src/ui_close.h (the -close values and the SDL
# window's two-step close) natively; then, when MinGW-w64 and Wine are here
# (CLOSE_WINE=0 skips it), src/close_win.h - the Windows dialog, hiding to
# the notification area and back, a plain WM_CLOSE - on a stand-in window
# under Wine (tests/test_close_win.c).
set -e
cd "$(dirname "$0")/.."
B=build/close-test
mkdir -p $B
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/test_close tests/test_close.c
$B/test_close
if [ "$CLOSE_WINE" != 0 ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null; then
    # both programs' manifests must be resource ID 1 (else Windows ignores them)
    for r in vslop manager; do
        x86_64-w64-mingw32-windres -Isrc src/$r.rc -O res -o $B/$r.res
        x86_64-w64-mingw32-windres -i $B/$r.res -O rc | grep -A2 'Type: 24' | grep -q 'Name: 1\.' ||
            { echo "FAIL: src/$r.rc: the manifest is not resource ID 1"; exit 1; }
    done
    x86_64-w64-mingw32-windres src/vslop.rc -O coff -o $B/vslop_res.o
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $B/test_close_win.exe \
        tests/test_close_win.c $B/vslop_res.o -luser32 -lshell32
    WINEDEBUG=-all timeout 120 wine $B/test_close_win.exe >$B/wlog 2>&1 || true
    tr -d '\r' <$B/wlog
    tr -d '\r' <$B/wlog | grep -q '^PASS' || { echo "FAIL: close button under Wine"; exit 1; }
else
    echo "SKIP: the Windows close dialog (needs MinGW-w64 and Wine)"
fi
