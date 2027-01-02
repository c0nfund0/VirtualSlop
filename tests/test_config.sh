#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# -config FILE (src/core/vslop_config.c): tests/test_config.c with ASan and UBSan,
# then built with MinGW and run under Wine for the Windows path rules and
# file names, when both are here (CONFIG_WINE=0 skips that part). Last, the
# real vslop with a config that names a missing disk must say so.
set -e
# (leak checks off: the argv cfg_expand_argv() makes lives as long as the process)
cd "$(dirname "$0")/.."
TIDY="build/config-test"; . tests/tidy.sh
B=build/config-test
rm -rf $B; mkdir -p $B/scratch
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_config tests/test_config.c src/core/vslop_config.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_config $B/scratch >$B/log 2>&1 || { cat $B/log; echo "FAIL: config file unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"

MINGW=x86_64-w64-mingw32-gcc
if [ "$CONFIG_WINE" != 0 ] && command -v wine >/dev/null && command -v $MINGW >/dev/null; then
    x86_64-w64-mingw32-windres src/vslop.rc -O coff -o $B/vslop_res.o
    $MINGW -std=gnu11 -O1 -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $B/test_config.exe tests/test_config.c src/core/vslop_config.c $B/vslop_res.o
    mkdir -p $B/wscratch
    WINEDEBUG=-all timeout 120 wine $B/test_config.exe 'build\config-test\wscratch' >$B/wlog 2>&1 ||
        { cat $B/wlog; echo "FAIL: config file unit test under Wine"; exit 1; }
    msg="$msg; under Wine: $(tr -d '\r' <$B/wlog | tail -n 1)"
    grep -q "^note:" $B/wlog && msg="$msg ($(tr -d '\r' <$B/wlog | grep '^note:' | sed 's/^note: //'))"
fi

# the real program: options reach its parser, file errors carry the line
if [ -x build/vslop ]; then
    printf 'm = 64\nbios = no such fw.fd\n' >"$B/scratch/vm one.cfg"
    out="$(build/vslop -config "$B/scratch/vm one.cfg" 2>&1 || true)"
    echo "$out" | grep -q "cannot open $B/scratch/no such fw.fd" ||
        { echo "$out"; echo "FAIL: vslop -config did not resolve the firmware next to the file"; exit 1; }
    printf 'm = 64\nfloppy = x\n' >"$B/scratch/bad.cfg"
    out="$(build/vslop -config "$B/scratch/bad.cfg" 2>&1 || true)"
    echo "$out" | grep -q "line 2: unknown option 'floppy'" ||
        { echo "$out"; echo "FAIL: vslop -config did not report the bad line"; exit 1; }
    printf 'format = 2\nm = 64\ndisk = bus=ahci,file=gone disk.img\n' >"$B/scratch/v2.cfg"
    out="$(build/vslop -config "$B/scratch/v2.cfg" 2>&1 || true)"
    echo "$out" | grep -q "cannot open $B/scratch/gone disk.img" ||
        { echo "$out"; echo "FAIL: vslop -config did not open a format 2 disk line next to the file"; exit 1; }
    printf 'format = 3\nm = 64\n' >"$B/scratch/v3.cfg"
    out="$(build/vslop -config "$B/scratch/v3.cfg" 2>&1 || true)"
    echo "$out" | grep -q "newer vslop" || { echo "$out"; echo "FAIL: vslop -config took a format 3 file"; exit 1; }
    msg="$msg; build/vslop reads it (format 1 and 2, refuses 3)"
fi
echo "PASS: config files: $msg"
