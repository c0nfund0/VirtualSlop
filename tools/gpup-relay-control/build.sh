#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# test1-relay-control (docs/GPUP_PLAN.md): cross-compile gpup-relay-control.exe
# with the repo's MinGW toolchain. The relay is vslop's own code, linked in:
# src/dev/dev_gpupv.c (+ _present.c), src/host/gpup_kmt_win.c, relay_seam.c.
# Output: build/gpup-relay-control/gpup-relay-control.exe (from the repo root).
set -eu
cd "$(dirname "$0")/../.."
MINGW=${MINGW:-x86_64-w64-mingw32-gcc}
OUT=build/gpup-relay-control
mkdir -p "$OUT"
T=tools/gpup-relay-control
FLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Werror -D__USE_MINGW_ANSI_STDIO=1 -Isrc -I$T"
SRCS="$T/relay_control.c $T/relay_hook_win.c $T/relay_seam.c src/dev/dev_gpupv.c src/dev/dev_gpupv_present.c src/host/gpup_kmt_win.c"
OBJS=
for s in $SRCS; do
    o="$OUT/$(basename "$s" .c).o"
    OBJS="$OBJS $o"
    echo "$s"
    $MINGW $FLAGS -c -o "$o" "$s"   # one at a time: the DEV machine stalls under heavy parallel builds
done
$MINGW -o "$OUT/gpup-relay-control.exe" $OBJS -static -ld3d11 -ldxgi -lpsapi -luuid
echo "built $OUT/gpup-relay-control.exe"
