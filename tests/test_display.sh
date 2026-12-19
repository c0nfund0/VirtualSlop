#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The shared screen renderer (src/dev/dev_display.c) without a hypervisor:
# tests/test_display.c puts known text, attributes and cursor states into the
# machine model and checks the pixels; with ASan and UBSan when the compiler
# has them. Built twice when SDL2 is there (as the Makefile finds it): the
# second build also opens the Linux window (src/ui_sdl.h) under SDL's dummy
# video driver and checks its key and mouse translation. The test screens
# are written to build/display-test/*.png to look at.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/display-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN"
cc $CF -Isrc -o $B/test_display tests/test_display.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_display $B >$B/log 2>&1 || { cat $B/log; echo "FAIL: display renderer"; exit 1; }
python3 - $B/display_text.png $B/display_13h.png <<'PY'
import struct, sys, zlib
for p, size in zip(sys.argv[1:], [(720, 400), (320, 200)]):
    d = open(p, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n', p
    i, idat, ihdr = 8, b'', None
    while i < len(d):
        n, = struct.unpack('>I', d[i:i + 4]); t = d[i + 4:i + 8]; body = d[i + 8:i + 8 + n]
        assert zlib.crc32(t + body) & 0xffffffff == struct.unpack('>I', d[i + 8 + n:i + 12 + n])[0], p
        if t == b'IHDR': ihdr = struct.unpack('>IIBBBBB', body)
        if t == b'IDAT': idat += body
        i += 12 + n
    assert ihdr[:2] == size, (p, ihdr)
    assert len(zlib.decompress(idat)) == size[1] * (1 + 3 * size[0]), p
PY
MSG="$(tail -n 1 $B/log)"
SDLF=$(make -s --no-print-directory sdl-flags 2>/dev/null || true)
if [ -n "$SDLF" ]; then
    cc $CF $(echo "$SDLF" | sed -n 1p) -Isrc -o $B/test_display_sdl tests/test_display.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX $(echo "$SDLF" | sed -n 2p)
    ASAN_OPTIONS=detect_leaks=0 SDL_VIDEODRIVER=dummy $RUN $B/test_display_sdl >$B/log_sdl 2>&1 || { cat $B/log_sdl; echo "FAIL: display renderer with the SDL2 window"; exit 1; }
    MSG="$MSG; $(tail -n 1 $B/log_sdl)"
fi
echo "PASS: display renderer: $MSG; pictures in $B"
