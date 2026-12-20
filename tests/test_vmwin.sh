#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The VM window's menus and host key: src/ui_vmwin.h natively (the host
# key, the chords, asking twice, the title, the VM's name); then, when
# MinGW-w64 and Wine are here (VMWIN_WINE=0 skips it), src/vmwin_win.h on a
# stand-in window under Wine (tests/test_vmwin_win.c): the menu bar,
# WM_COMMAND routing, Reset/Power off asking with Cancel the default, the
# host key's chords, F11/F12/Alt to the guest, full screen. Pictures of
# the window with its menus: build/vmwin-shots/*.png.
# covers: src/ui_vmwin.h src/vmwin_win.h src/vmwin_usb_win.h src/ui_usbmenu.h src/usb_helper_win.h src/usbipd_win.h src/manager_usb.h tests/test_usbipd_stub.c
set -e
cd "$(dirname "$0")/.."
B=build/vmwin-test
S=build/vmwin-shots
mkdir -p $B $S
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/test_vmwin tests/test_vmwin.c src/core/vslop_config.c
$B/test_vmwin
if [ "$VMWIN_WINE" != 0 ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null; then
    x86_64-w64-mingw32-windres -Isrc src/vslop.rc -O coff -o $B/vslop_res.o
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $B/test_vmwin_win.exe \
        tests/test_vmwin_win.c src/core/vslop_config.c $B/vslop_res.o -luser32 -lgdi32 -lshell32
    # the USB menu's stand-ins: usbipd.exe, and the same program as winget.exe (tests/test_usbipd_stub.c)
    mkdir -p $B/usbipd
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Werror -municode -o $B/usbipd/usbipd.exe tests/test_usbipd_stub.c
    cp $B/usbipd/usbipd.exe $B/usbipd/winget.exe
    USBSTUB="$(winepath -w $B/usbipd/usbipd.exe 2>/dev/null || echo $B/usbipd/usbipd.exe)"
    rm -f $S/*.bmp $S/*.png
    # a virtual desktop of its own: the pictures show this window and nothing else of the screen
    WINEDEBUG=-all timeout 120 wine explorer /desktop=vmwintest,800x520 "$(winepath -w $B/test_vmwin_win.exe)" \
        "$(winepath -w $S 2>/dev/null || echo $S)" "$USBSTUB" >$B/wlog 2>&1 || true
    if ! tr -d '\r' <$B/wlog | grep -q '^PASS'; then
        # Wine 9 (CI) prints nothing from inside explorer /desktop: run it plain
        echo "note: no result from the virtual desktop; running without it"
        rm -f $S/*.bmp
        WINEDEBUG=-all timeout 120 wine "$(winepath -w $B/test_vmwin_win.exe)" \
            "$(winepath -w $S 2>/dev/null || echo $S)" "$USBSTUB" >$B/wlog 2>&1 || true
    fi
    tr -d '\r' <$B/wlog
    tr -d '\r' <$B/wlog | grep -q '^PASS' || { echo "FAIL: VM window menus under Wine"; exit 1; }
    python3 - $S/*.bmp <<'PY'
import struct, sys, zlib
for p in sys.argv[1:]:
    if not p.endswith('.bmp'): continue
    d = open(p, 'rb').read()
    off, = struct.unpack_from('<I', d, 10)
    w, h = struct.unpack_from('<ii', d, 18)
    row = (w * 3 + 3) & ~3
    raw = b''.join(b'\0' + bytes(c for px in range(w) for c in reversed(d[off + (h - 1 - y) * row + px * 3: off + (h - 1 - y) * row + px * 3 + 3])) for y in range(h))
    chunk = lambda t, b: struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, abs(h), 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b'')
    open(p[:-4] + '.png', 'wb').write(png)
PY
    rm -f $S/*.bmp
    echo "pictures: $(ls $S/*.png 2>/dev/null | tr '\n' ' ')"
else
    echo "SKIP: the Windows menus (needs MinGW-w64 and Wine)"
fi
