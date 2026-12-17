#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# src/attach.h (the screen/input protocol for viewers of a headless vslop):
# a writer and a reader thread, ASan + UBSan. No hypervisor needed.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/attach-test
cc -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -pthread -o build/attach-test/test_attach tests/test_attach.c
build/attach-test/test_attach
# The Windows transport (attach_win.h + attach_view_win.h) under Wine,
# when MinGW-w64 and Wine are here (ATTACH_WINE=0 skips it).
if [ "$ATTACH_WINE" != 0 ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null; then
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -o build/attach-test/test_attach_win.exe \
        tests/test_attach_win.c -luser32 -lgdi32 -ladvapi32
    WINEDEBUG=-all timeout 120 wine build/attach-test/test_attach_win.exe >build/attach-test/wlog 2>&1 || true
    tr -d '\r' <build/attach-test/wlog
    tr -d '\r' <build/attach-test/wlog | grep -q '^PASS' || { echo "FAIL: attach under Wine"; exit 1; }
else
    echo "SKIP: attach's Windows transport (needs MinGW-w64 and Wine)"
fi
