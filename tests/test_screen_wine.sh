#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/guest-agent/win/vslop-screen.c tools/guest-agent/win/screen_* src/host/hcs_fast_win.c
# The guest's screen capture under Wine, with its real threads, GDI and
# socket, and a stand-in for desktop duplication (tests/
# stub_screen_dxgi.c) that is slow to make and lost again and again, as
# with a full-screen game. tests/screen_host.py is the host's end. The
# picture must go on through every loss, come from the duplication once
# one holds, and need no second HELLO. Needs wine, mingw and Xvfb, or an X
# server for tests named in VSLOP_TEST_DISPLAY (never the user's own).
set -e
cd "$(dirname "$0")/.."
MINGW=x86_64-w64-mingw32-gcc
if [ "$SCREEN_WINE" = 0 ] || ! command -v wine >/dev/null || ! command -v $MINGW >/dev/null; then
    echo "SKIP: screen capture under Wine (needs wine and mingw)"; exit 0
fi
B=${SCREEN_WINE_DIR:-$PWD/build/screen-wine}
mkdir -p "$B"
XPID=
if [ -n "$VSLOP_TEST_DISPLAY" ]; then
    DISPLAY=$VSLOP_TEST_DISPLAY
elif command -v Xvfb >/dev/null; then
    rm -f "$B/display"   # not the last run's number
    Xvfb -displayfd 3 -screen 0 1280x720x24 -nolisten tcp 3>"$B/display" >/dev/null 2>&1 &
    XPID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do [ -s "$B/display" ] && break; sleep 0.25; done
    [ -s "$B/display" ] || { echo "SKIP: screen capture under Wine (Xvfb does not start)"; exit 0; }
    DISPLAY=:$(cat "$B/display")
else
    echo "SKIP: screen capture under Wine (no Xvfb, no VSLOP_TEST_DISPLAY)"; exit 0
fi
export DISPLAY
W=tools/guest-agent/win
$MINGW -O2 -std=gnu11 -Wall -Wextra -Werror -s -Isrc -I$W -municode -mwindows -o "$B/screen-stub.exe" \
    $W/vslop-screen.c $W/screen_dup.c $W/screen_core.c $W/screen_sound.c tests/stub_screen_dxgi.c tests/stub_sound_wasapi.c \
    -lws2_32 -lgdi32 -luser32 -lshell32 -ladvapi32 -lwtsapi32 -luserenv -lcfgmgr32 -lole32 -luuid
export WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="   # no Mono, no Gecko
trap '[ -z "$XPID" ] || kill $XPID 2>/dev/null' EXIT
# the Wine prefix all tests share ($WINEPREFIX, ~/.wine): never wineserver -k here
timeout 60 wineserver -w || true   # a test before this one may have left Wine on another display
[ -d "${WINEPREFIX:-$HOME/.wine}/drive_c/windows/system32" ] || wineboot -i >/dev/null 2>&1

# run NAME SECONDS STUB_DUP [STALL_AT STALL_MS]
run() {
    name=$1 secs=$2 stub=$3; shift 3
    : >"$B/port"
    python3 tests/screen_host.py "$B/port" "$secs" "$@" >"$B/$name.json" &
    hp=$!
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do [ -s "$B/port" ] && break; sleep 0.1; done
    STUB_DUP="$stub" VSLOP_FV_TCP=$(cat "$B/port") timeout 120 wine "$B/screen-stub.exe" -seconds $((secs + 3)) \
        -log "$(winepath -w "$B/$name.log")" >/dev/null 2>&1 &
    wp=$!
    wait $hp || { echo "FAIL: $name: the host's end"; exit 1; }
    wait $wp || true
    if grep STUB: "$B/$name.log"; then echo "FAIL: $name: the duplication was used wrongly"; exit 1; fi
}
# check NAME CONDITION...: python expressions over the host's result r
check() {
    n=$1; shift
    python3 - "$B/$n" "$@" <<'P' || { tail -30 "$B/$n.log"; exit 1; }
import json, sys
r = json.load(open(sys.argv[1] + ".json"))
name = sys.argv[1].rsplit("/", 1)[1]
for c in ["not r['bad']", "r['order'] == 0"] + sys.argv[2:]:
    if not eval(c):
        r["stats"] = r["stats"][-3:]
        sys.exit("FAIL: %s: %s\n%s" % (name, c, r))
print("screen: %s: %d frames (%d by GDI), longest gap %d ms, %d HELLO, switches %s"
      % (name, r["frames"], r["gdi"], r["gap_ms"], r["hellos"], r["switches"]))
P
}

# scenario NAME SECONDS STUB_DUP STALL CONDITION...: once more if it fails (a
# busy machine stops every process for a moment; a gap the program makes
# is there each time)
scenario() {
    n=$1 secs=$2 stub=$3 stall=$4; shift 4
    run "$n" "$secs" "$stub" $stall
    ( check "$n" "$@" ) && return
    echo "screen: $n: a second time"
    run "$n" "$secs" "$stub" $stall
    check "$n" "$@"
}
CAPS="r['caps'][-2:] == [0, 1] and r['caps'].count(1) == 1"

# three lost at once: made again with the same device, without the long pauses
scenario again 7 "350 3 0 10 4" "" "r['gap_ms'] < 250" "r['hellos'] == 1" "$CAPS" \
    "[x[1] for x in r['switches']] == ['gdi', 'dup']" "r['switches'][1][0] < 4" "r['dup'] > 100"
# twenty lost at once, 350 ms to open each anew: GDI all the while
scenario storm 13 "350 20 0 10 4" "" "r['gap_ms'] < 250" "r['hellos'] == 1" "$CAPS" \
    "[x[1] for x in r['switches']] == ['gdi', 'dup']" "r['switches'][1][0] > 5" "r['dup'] > 100"
# lost after 3 s of use: GDI goes on at once, then the next one
scenario lost 10 "350 0 3000 10 4" "" "r['gap_ms'] < 250" "r['hellos'] == 1" "$CAPS" \
    "[x[1] for x in r['switches']] == ['gdi', 'dup', 'gdi', 'dup']"
# 20000 mouse moves at once: added up, so that the next key does not wait behind them
FV_INPUT=20000; export FV_INPUT
scenario input 6 "50 0 0 7 9" "" "r['ack_ms'] is not None" "r['ack_ms'] < 400"
unset FV_INPUT
# the host stands still for 400 ms: no old picture after it, and the stream goes on
scenario stall 8 "50 0 0 7 9" "4 400" "r['hellos'] == 1" "r['gap_ms'] < 250" "r['dup'] > 300"

# the real host side (receiver, presenter, window) with the same guest program
$MINGW -O2 -std=gnu11 -Wall -Wextra -Werror -s -Isrc -municode -o "$B/fast-host.exe" tests/test_fast_host_win.c src/core/fastview.c \
    src/core/log.c -lws2_32 -lgdi32 -luser32 -luuid
: >"$B/port"
VSLOP_DEBUG=hcs timeout 60 wine "$B/fast-host.exe" "$(winepath -w "$B/port")" 10 >"$B/host.out" 2>"$B/host.err" &
hp=$!
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do [ -s "$B/port" ] && break; sleep 0.2; done
STUB_DUP="50 0 0 10 4" VSLOP_FV_TCP=$(cat "$B/port") timeout 60 wine "$B/screen-stub.exe" -seconds 8 \
    -log "$(winepath -w "$B/guest.log")" >/dev/null 2>&1 &
wp=$!
wait $hp || { cat "$B/host.out" "$B/host.err"; tail -20 "$B/guest.log"; echo "FAIL: the host side"; exit 1; }
cat "$B/host.out"
wait $wp || true
echo "PASS: screen capture under Wine"
