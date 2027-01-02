#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The shared command line (src/core/options.c, src/ctl/ctl_options.c):
# tests/test_options.c on the stub platform with ASan and UBSan; then the
# help of both programs: build/vslop's, and build/vslop.exe's under Wine
# (with stand-in winhv*.dll, as the help needs no hypervisor; OPTIONS_WINE=0
# skips it). Each must name every -config key and the same shared options.
# covers: src/core/options.c src/ctl/ctl_options.c src/core/vslop_config.h
set -e
cd "$(dirname "$0")/.."
TIDY="build/options-test"; . tests/tidy.sh
B=build/options-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_options tests/test_options.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_options >$B/log 2>&1 || { cat $B/log; echo "FAIL: options unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"

# the options a help text names (first word of its lines and the ones in them)
names() { tr -d '\r' <"$1" | grep -oE '(^|[][ (;])-[a-z][a-z0-9-]*' | sed 's/^[][ (;]//' | sort -u; }
keys() { grep -oE '\{ "[a-z-]+", CFG_(FLAG|VALUE|PATH|SHARE|AUDIO|ONOFF) \}' src/core/vslop_config.h | sed 's/{ "//; s/",.*//' | sort -u; }
check_help() {   # FILE WHAT [KEY NOT FOR THIS BUILD]
    for k in $(keys); do
        [ "$k" = "$3" ] && continue
        names "$1" | grep -qx -- "-$k" || { echo "FAIL: $2 help does not name -$k (a -config key)"; exit 1; }
    done
}
[ -x build/vslop ] || { echo "$msg (build/vslop not built: help not checked)"; exit 0; }
build/vslop -help >$B/help-linux.txt 2>&1 || true
check_help $B/help-linux.txt build/vslop gditext   # -gditext: Windows only
msg="$msg; build/vslop's help names every -config key it takes"

MINGW=x86_64-w64-mingw32-gcc
if [ "$OPTIONS_WINE" != 0 ] && [ -f build/vslop.exe ] && command -v wine >/dev/null && command -v $MINGW >/dev/null; then
    mkdir -p $B/win
    cp build/vslop.exe $B/win/
    for dll in winhvplatform winhvemulation; do   # every function vslop.exe imports from it, failing
        x86_64-w64-mingw32-objdump -p build/vslop.exe |
            awk -v d="DLL Name: $dll.dll" 'index($0, d) { on = 1; next } /DLL Name:/ { on = 0 } on && NF == 3 && $3 ~ /^WHv/ { print $3 }' |
            sed 's/.*/__declspec(dllexport) long &(void) { return (long)0x80004001; }/' >$B/win/$dll.c
        $MINGW -shared -o $B/win/$dll.dll $B/win/$dll.c
    done
    WINEDEBUG=-all timeout 120 wine $B/win/vslop.exe -help >$B/help-win.txt 2>&1 || true
    grep -q "Windows Hypervisor Platform" $B/help-win.txt || { cat $B/help-win.txt; echo "FAIL: vslop.exe -help under Wine"; exit 1; }
    check_help $B/help-win.txt build/vslop.exe
    # the shared options: what one names and the other does not is one platform's own
    # (-k: WinDbg's, in -serial pipe:'s help)
    names $B/help-linux.txt >$B/n-linux; names $B/help-win.txt >$B/n-win
    only="$(comm -3 $B/n-linux $B/n-win | tr -d '\t' | tr '\n' ' ')"
    expect="-attach -attach-owner -batch -expect -failon -gditext -hcs-cert -iotrace -k -keys -screenshot -service -service-timeout -settle -timeout -trace -waitfor "
    [ "$only" = "$expect" ] || { echo "FAIL: options in one help only: $only (expected: $expect)"; exit 1; }
    msg="$msg; vslop.exe's too (under Wine), and both name the same shared options"
fi
# an option nothing takes, a missing value, nothing to boot: one line saying why (not the bare help)
err() { build/vslop "$@" 2>&1 >/dev/null | head -1; }
[ "$(err -bogus-option)" = "vslop: unknown option -bogus-option" ] || { echo "FAIL: unknown option: $(err -bogus-option)"; exit 1; }
[ "$(err -fda x.img -m)" = "vslop: -m needs a value after it" ] || { echo "FAIL: missing value: $(err -fda x.img -m)"; exit 1; }
case "$(err -attach x)" in *"Windows build only"*) ;; *) echo "FAIL: the other build's option: $(err -attach x)"; exit 1;; esac
case "$(err -m 64)" in "vslop: nothing to start from"*) ;; *) echo "FAIL: nothing to boot: $(err -m 64)"; exit 1;; esac
build/vslop -help >/dev/null 2>&1 || { echo "FAIL: -help does not end with 0"; exit 1; }
msg="$msg; unknown options, missing values and nothing to boot say why"
echo "$msg"
