#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-agent on Linux: the screen follows the VM window's size on an X11
# desktop that does not do it itself. A made-up /sys/class/drm (--drm) and
# a made-up xrandr that keeps the screen's size in a file.
# covers: tools/guest-agent/vslop-agent.c
set -e
cd "$(dirname "$0")/.."
B=build/agent-resize-test
rm -rf $B; mkdir -p $B/bin $B/run $B/drm/card0 $B/drm/card0-Virtual-1 $B/drm/card0-Virtual-2 $B/drm/card0-HDMI-A-1
B=$(cd $B && pwd)
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/vslop-agent tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c
cat >$B/bin/xrandr <<EOF
#!/bin/sh
case "\$*" in
--current) printf 'Screen 0: minimum 320 x 200, current 9 x 9\nVirtual-1 connected primary %s+0+0 (normal left) 0mm x 0mm\n   1280x800 59.99*+\n' "\$(cat $B/screen)" ;;
"--output Virtual-1 --auto") head -n 1 $B/drm/card0-Virtual-1/modes >$B/screen; echo set >>$B/sets ;;
*) echo "\$*" >>$B/odd; exit 1 ;;
esac
EOF
chmod +x $B/bin/xrandr
mode() { printf '%s\n640x480\n' "$1" >$B/m.new; mv $B/m.new $B/drm/card0-Virtual-1/modes; }
sets() { [ -f $B/sets ] && wc -l <$B/sets || echo 0; }
A=
trap '[ -z "$A" ] || kill $A 2>/dev/null || :' EXIT
fail() { echo "FAIL: agent resize: $1 (screen $(cat $B/screen), set $(sets) times)"; cat $B/log; exit 1; }
start() {   # the environment's WAYLAND_DISPLAY and options as given
    env PATH="$B/bin:$PATH" DISPLAY=:none HOME=$B XDG_RUNTIME_DIR=$B/run ASAN_OPTIONS=detect_leaks=0 "$@" \
        $B/vslop-agent --port $B/noport --clip none --drm $B/drm $OPT >$B/log 2>&1 &
    A=$!
    sleep 1
}
stop() { kill $A; wait $A 2>/dev/null || :; A=; }
: >$B/drm/card0-HDMI-A-1/modes
: >$B/drm/card0-Virtual-2/modes
echo 1024x768 >$B/screen
mode 1280x800
OPT=
start WAYLAND_DISPLAY= XDG_CURRENT_DESKTOP=GNOME
sleep 2
[ "$(sets)" = 0 ] || fail "a size the user had at the start was changed"
mode 1600x904; sleep 0.9
[ "$(sets)" = 0 ] || fail "the desktop got no time to do it itself"
sleep 2
[ "$(cat $B/screen)" = 1600x904 ] && [ "$(sets)" = 1 ] || fail "the new size was not set"
mode 1440x900; echo 1440x900 >$B/screen; sleep 3
[ "$(sets)" = 1 ] || fail "set again though the desktop had done it"
echo 800x600 >$B/screen; sleep 3
[ "$(sets)" = 1 ] || fail "the user's own mode was changed"
echo '1x' >$B/drm/card0-Virtual-1/modes; sleep 2
echo 1920x1080 >$B/drm/card0-Virtual-2/modes; mode 1700x1000; sleep 3
[ "$(sets)" = 1 ] || fail "acted with two screens"
: >$B/drm/card0-Virtual-2/modes
stop
for w in "WAYLAND_DISPLAY=wayland-0:" "WAYLAND_DISPLAY=:--no-resize"; do
    OPT=${w#*:}
    start "${w%%:*}"
    mode 1280x720; sleep 3; mode 1360x768; sleep 1
    [ "$(sets)" = 1 ] || fail "acted with $w"
    stop
done
OPT=
start WAYLAND_DISPLAY= XDG_CURRENT_DESKTOP=XFCE
mode 1504x900; sleep 1
[ "$(cat $B/screen)" = 1504x900 ] && [ "$(sets)" = 2 ] || fail "Xfce: not set at once"
stop
[ ! -f $B/odd ] || fail "unexpected xrandr command: $(cat $B/odd)"
echo "PASS: vslop-agent sets the VM window's size on an X11 desktop that does not (and leaves the user's own mode, Wayland and two screens alone)"
