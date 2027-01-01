#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The VM window's menus and host key: src/ui_vmwin.h natively (the host
# key, the chords, asking twice, the title, the VM's name); src/ui_pause.h
# (a paused VM's picture); then, when
# MinGW-w64 and Wine are here (VMWIN_WINE=0 skips it), src/vmwin_win.h on a
# stand-in window under Wine (tests/test_vmwin_win.c): the menu bar,
# WM_COMMAND routing, Reset/Power off asking with Cancel the default, the
# host key's chords, F11/F12/Alt to the guest, full screen; AltGr's made-up
# left Ctrl kept from the guest (src/ui_altgr.h natively, src/altgr_win.h
# under Wine). Pictures of
# the window with its menus: build/vmwin-shots/*.png. Then src/monwin_win.h
# (the windows of monitors 2-4) on stand-in machine functions
# (tests/test_monwin_win.c): minimized stays minimized, the X disconnects.
# Then src/seam_win.h (seamless mode's window: tests/test_seam_win.c): where
# it starts, the host key + drag, where the normal window comes back.
# covers: src/core/engine.c src/ui_vmwin.h src/ui_pause.h src/vmwin_win.h src/vmwin_usb_win.h src/manager_usb.h src/ui_altgr.h src/altgr_win.h src/attach_view_win.h src/monwin_win.h src/seam_win.h src/ui_seamless.h src/live_dlg_win.h src/live_cpu_win.h src/live_mem_win.h src/manager_cpu.h src/manager_mem.h
set -e
cd "$(dirname "$0")/.."
B=build/vmwin-test
S=build/vmwin-shots
mkdir -p $B $S
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/test_vmwin tests/test_vmwin.c src/core/vslop_config.c src/core/engine.c
$B/test_vmwin
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/test_pause_overlay tests/test_pause_overlay.c
$B/test_pause_overlay $S   # also build/vmwin-shots/paused-*.ppm
if [ "$VMWIN_WINE" != 0 ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null; then
    x86_64-w64-mingw32-windres -Isrc src/vslop.rc -O coff -o $B/vslop_res.o
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $B/test_vmwin_win.exe \
        tests/test_vmwin_win.c src/core/vslop_config.c src/core/engine.c $B/vslop_res.o -luser32 -lgdi32 -lshell32
    rm -f $S/*.bmp $S/*.png
    # a virtual desktop of its own: the pictures show this window and nothing else of the screen
    WINEDEBUG=-all timeout 120 wine explorer /desktop=vmwintest,800x520 "$(winepath -w $B/test_vmwin_win.exe)" \
        "$(winepath -w $S 2>/dev/null || echo $S)" >$B/wlog 2>&1 || true
    if ! tr -d '\r' <$B/wlog | grep -q '^PASS'; then
        # Wine 9 (CI) prints nothing from inside explorer /desktop: run it plain
        echo "note: no result from the virtual desktop; running without it"
        rm -f $S/*.bmp
        WINEDEBUG=-all timeout 120 wine "$(winepath -w $B/test_vmwin_win.exe)" \
            "$(winepath -w $S 2>/dev/null || echo $S)" >$B/wlog 2>&1 || true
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
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $B/test_monwin_win.exe \
        tests/test_monwin_win.c -luser32 -lgdi32
    WINEDEBUG=-all timeout 120 wine "$(winepath -w $B/test_monwin_win.exe)" >$B/mlog 2>&1 || true
    tr -d '\r' <$B/mlog | grep -v '^vslop: '
    tr -d '\r' <$B/mlog | grep -q '^PASS' || { echo "FAIL: monitor windows under Wine"; exit 1; }
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $B/test_seam_win.exe \
        tests/test_seam_win.c src/core/vslop_config.c src/core/engine.c $B/vslop_res.o -luser32 -lgdi32 -lshell32
    WINEDEBUG=-all timeout 120 wine explorer /desktop=seamtest,1600x1000 "$(winepath -w $B/test_seam_win.exe)" >$B/slog 2>&1 || true
    tr -d '\r' <$B/slog | grep -q '^PASS' ||   # as above: Wine 9 prints nothing from there
        WINEDEBUG=-all timeout 120 wine "$(winepath -w $B/test_seam_win.exe)" >$B/slog 2>&1 || true
    tr -d '\r' <$B/slog
    tr -d '\r' <$B/slog | grep -q '^PASS' || { echo "FAIL: seamless mode's window under Wine"; exit 1; }
else
    echo "SKIP: the Windows menus (needs MinGW-w64 and Wine)"
fi
