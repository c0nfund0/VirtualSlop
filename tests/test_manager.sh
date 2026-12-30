#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/manager_* src/manager.rc src/manager.manifest src/usbipd_win.h src/disk/linked_clones.h src/core/engine.c src/core/hcs_doc.c src/disk/img_read.c src/disk/vhd_write.c src/disk/disk_vhdx.c src/disk/fve_probe.c
# The VM manager's logic (src/manager_core.h): tests/test_manager.c with
# ASan and UBSan. Then, when MinGW-w64 and Wine are here (MANAGER_WINE=0
# skips it), build/vslop-manager.exe --selftest under Wine: it creates a VM
# in a scratch library, reads it back, checks its quoting against Windows'
# own CommandLineToArgvW, starts a child (tests/test_mgr_child.c, which
# echoes its command line) the way it starts vslop.exe, checks console.log,
# and draws its windows into BMPs: the main window, every settings page,
# the Snapshots and Captures windows and the small dialogs, copied to build/manager-shots/ (as PNG where Python has
# PIL) for a look at the layout. Wine draws them in its own style: Windows'
# look differs.
set -e
cd "$(dirname "$0")/.."
B=build/manager-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_manager tests/test_manager.c src/core/vslop_config.c src/net/net_inet_proto.c src/net/net_seal.c \
    src/core/engine.c src/core/hcs_doc.c src/core/json_w.c src/disk/img_read.c src/disk/inflate.c src/disk/vhd_write.c src/disk/disk_vhdx.c src/disk/fve_probe.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
$RUN $B/test_manager >$B/log 2>&1 || { cat $B/log; echo "FAIL: manager unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"

# the self-test must run this tree's manager, not an older build left in build/
if [ "$MANAGER_WINE" != 0 ] && command -v wine >/dev/null && command -v x86_64-w64-mingw32-gcc >/dev/null; then
    make -s build/vslop-manager.exe || { echo "FAIL: build/vslop-manager.exe does not build"; exit 1; }
fi
if [ "$MANAGER_WINE" != 0 ] && command -v wine >/dev/null && [ -f build/vslop-manager.exe ]; then
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Werror -municode -o $B/test_mgr_child.exe tests/test_mgr_child.c
    mkdir -p $B/usbipd
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Werror -municode -o $B/usbipd/usbipd.exe tests/test_usbipd_stub.c
    cp $B/usbipd/usbipd.exe $B/usbipd/winget.exe   # the same stand-in answers "winget install"
    cp build/vslop-manager.exe $B/
    # the import of a command line asks the real vslop.exe (-check-args), with stand-in winhv*.dll
    CHECK_ARG=""
    if [ -f build/vslop.exe ]; then
        mkdir -p $B/win
        cp build/vslop.exe $B/win/
        for dll in winhvplatform winhvemulation; do
            x86_64-w64-mingw32-objdump -p build/vslop.exe |
                awk -v d="DLL Name: $dll.dll" 'index($0, d) { on = 1; next } /DLL Name:/ { on = 0 } on && NF == 3 && $3 ~ /^WHv/ { print $3 }' |
                sed 's/.*/__declspec(dllexport) long &(void) { return (long)0x80004001; }/' >$B/win/$dll.c
            x86_64-w64-mingw32-gcc -shared -o $B/win/$dll.dll $B/win/$dll.c
        done
        CHECK_ARG='build\manager-test\win\vslop.exe'
    fi
    # the Captures window's Delete goes to the Recycle Bin: Wine's is the
    # XDG trash, kept inside $B rather than the user's
    mkdir -p $B/xdg
    WINEDEBUG=-all XDG_DATA_HOME="$PWD/$B/xdg" timeout 180 wine $B/vslop-manager.exe --selftest 'build\manager-test\lib' --vslop 'build\manager-test\test_mgr_child.exe' ${CHECK_ARG:+--vslop-check "$CHECK_ARG"} ${CHECK_ARG:+--snap-vslop "$CHECK_ARG"} --usbipd 'build\manager-test\usbipd\usbipd.exe' \
        >$B/wlog 2>&1 || { tr -d '\r' <$B/wlog; echo "FAIL: vslop-manager.exe --selftest under Wine"; exit 1; }
    tr -d '\r' <$B/wlog | grep -q "^selftest: PASS" || { tr -d '\r' <$B/wlog; echo "FAIL: no PASS from --selftest"; exit 1; }
    S=build/manager-shots
    rm -rf $S; mkdir -p $S
    python3 - $B/lib $S <<'EOF' 2>/dev/null || cp $B/lib/*.bmp $S/
import sys, glob, os
from PIL import Image
for f in sorted(glob.glob(os.path.join(sys.argv[1], "*.bmp"))):
    Image.open(f).save(os.path.join(sys.argv[2], os.path.basename(f)[:-4] + ".png"))
EOF
    msg="$msg; vslop-manager.exe --selftest under Wine: $(tr -d '\r' <$B/wlog | grep '^selftest: PASS' | sed 's/^selftest: PASS *//')"
fi
echo "PASS: VM manager: $msg${S:+ (pictures in $S)}"
