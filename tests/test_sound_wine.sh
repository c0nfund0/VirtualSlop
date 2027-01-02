#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/host/hcs_audio_win.c tools/guest-agent/win/screen_sound.c tools/guest-agent/win/screen_sound.h
# A Windows guest's sound and microphone with the HCS engine, both ends'
# real programs, threads and sockets under Wine: tests/test_hcs_audio_win.c
# (the host's side) starts vslop-screen.exe -sound. TCP stands in for the
# Hyper-V socket and pretended devices for Windows' sound (tests/
# stub_sound_wasapi.c): no sound device is opened, nothing is heard or
# recorded. Not covered: src/host/wasapi_out_win.c and tools/guest-agent/
# win/sound_wasapi.c, the two WASAPI ends (they are compiled here).
# Needs wine and mingw; no display.
set -e
cd "$(dirname "$0")/.."
MINGW=x86_64-w64-mingw32-gcc
if [ "$SCREEN_WINE" = 0 ] || ! command -v wine >/dev/null || ! command -v $MINGW >/dev/null; then
    echo "SKIP: the guest's sound under Wine (needs wine and mingw)"; exit 0
fi
unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS
B=$PWD/build/sound-wine
mkdir -p "$B"
W=tools/guest-agent/win
CF="-O2 -std=gnu11 -Wall -Wextra -Werror -Isrc -I$W -Itests"
$MINGW $CF -s -municode -mwindows -o "$B/guest.exe" $W/vslop-screen.c $W/screen_dup.c $W/screen_core.c $W/screen_sound.c \
    tests/stub_screen_dxgi.c tests/stub_sound_wasapi.c \
    -lws2_32 -lgdi32 -luser32 -lshell32 -ladvapi32 -lwtsapi32 -luserenv -lcfgmgr32 -lole32 -luuid
$MINGW $CF -s -municode -o "$B/host.exe" tests/test_hcs_audio_win.c src/core/fastaudio.c src/core/log.c -lws2_32 -lole32 -luuid
$MINGW $CF -Wconversion -Wshadow -Wno-sign-conversion -c -o "$B/w.o" src/host/wasapi_out_win.c
$MINGW $CF -Wshadow -c -o "$B/w.o" $W/sound_wasapi.c
export WINEDEBUG=-all
# no Mono, no Gecko, and no sound driver at all
export WINEDLLOVERRIDES="mscoree,mshtml,winepulse.drv,winealsa.drv,wineoss.drv="
# the Wine prefix all tests share ($WINEPREFIX, ~/.wine): never wineserver -k here
timeout 60 wineserver -w || true   # a test before this one may have left Wine on another display
[ -d "${WINEPREFIX:-$HOME/.wine}/drive_c/windows/system32" ] || wineboot -i >/dev/null 2>&1
rm -f "$B/guest.log"
if ! timeout 150 wine "$B/host.exe" "$(winepath -w "$B/guest.exe")" "$(winepath -w "$B/guest.log")" >"$B/out" 2>"$B/err"; then
    cat "$B/out" "$B/err"; tail -30 "$B/guest.log"; echo "FAIL: the guest's sound under Wine"; exit 1
fi
cat "$B/out"
