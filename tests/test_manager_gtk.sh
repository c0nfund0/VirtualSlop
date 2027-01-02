#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/manager_gtk*.c src/manager_gtk.h src/manager_core.h src/manager_labels.h src/manager_mem.h src/manager_cpu.h src/manager_disk.h src/manager_import.h src/manager_cmdline.h src/ctl/vmlib.c src/vslop.ico
# vslop-manager for Linux (src/manager_gtk*.c): --selftest opens its real
# windows on a private Xvfb display, fills them in and checks the files; with
# /dev/kvm it also starts, pauses, snapshots and stops a VM of 16 MB
# (tests/bootdemo.img). It never uses the desktop it is run from: DISPLAY,
# WAYLAND_DISPLAY and the D-Bus session are dropped, HOME is the test's own,
# and "open the folder" is only noted.
#   XVFB=PATH   an Xvfb outside PATH      B=DIR   the build folder
#   ISO=FILE    also boots this Linux live CD and shuts it down (by hand)
#   SHOTS=DIR   where the pictures go     GTK_THEME, GDK_SCALE as for GTK
# Each run works in a new folder B/manager-gtk-test.*, which stays for a look
# at its pictures until "make clean".
# Skipped without GTK 3's headers or without Xvfb.
set -e
cd "$(dirname "$0")/.."
B="${B:-build}"
fail() { echo "FAIL: Linux manager: $*"; exit 1; }
skip() { echo "SKIP: Linux manager: $*"; exit 0; }
unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS XAUTHORITY SESSION_MANAGER VSLOP_LIBRARY
pkg-config --exists gtk+-3.0 2>/dev/null || skip "no GTK 3 headers (libgtk-3-dev)"
XVFB="${XVFB:-$(command -v Xvfb || true)}"
[ -n "$XVFB" ] && [ -x "$XVFB" ] || skip "no Xvfb (package xvfb)"
[ -x "$B/vslop" ] || skip "no $B/vslop (make $B/vslop)"
make -s B="$B" "$B/vslop-manager" || fail "vslop-manager does not build"

W="$(mktemp -d "$(realpath "$B")/manager-gtk-test.XXXXXX")"
XP="" RUN=""
cleanup() {
    RC=$?
    for f in "$W"/lib/*/running.pid; do   # a VM a failed test left
        [ -f "$f" ] && "$B/vslop" stop "$(dirname "$f")" --force --library "$W/lib" >/dev/null 2>&1
    done
    [ -n "$XP" ] && kill "$XP" 2>/dev/null
    [ -n "$RUN" ] && rm -rf "$RUN"
    [ $RC != 0 ] || rm -rf "${W:?}/lib" "${W:?}/home"   # the VMs' disks; the pictures stay
    true
}
trap cleanup EXIT
trap 'exit 1' INT TERM
mkdir -p "$W/home" "$W/config" "$W/lib/Boot Demo" "$W/shots"
RUN="$(mktemp -d /tmp/vslop-gtk.XXXXXX)"   # short: a control socket's path has at most 107 characters
SHOTS="${SHOTS:-$W/shots}"
mkdir -p "$SHOTS"
export HOME="$W/home" XDG_CONFIG_HOME="$W/config" XDG_RUNTIME_DIR="$RUN" XDG_CACHE_HOME="$W/home/.cache" XDG_DATA_HOME="$W/home/.local"
export GDK_BACKEND=x11 NO_AT_BRIDGE=1 GIO_USE_VFS=local GSETTINGS_BACKEND=memory GTK_USE_PORTAL=0

# Xvfb picks a free display number itself
"$XVFB" -displayfd 3 -screen 0 2600x1700x24 -nolisten tcp 3>"$W/display" >"$W/xvfb.log" 2>&1 &
XP=$!
i=0
while [ ! -s "$W/display" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -s "$W/display" ] || { cat "$W/xvfb.log"; skip "Xvfb does not start"; }
N="$(cat "$W/display")"

cp tests/bootdemo.img "$W/lib/Boot Demo/"
truncate -s 1M "$W/lib/Boot Demo/disk.img"
printf 'format = 2\nname = Boot Demo\nos = other\nm = 16\nfda = bootdemo.img\nhda = disk.img\nboot = a\nrtc = local\nnote = <b>not bold</b> &amp;\n' >"$W/lib/Boot Demo/vm.cfg"

"$B/vslop-manager" -version | grep -q "^vslop-manager [0-9]" || fail "-version"
if "$B/vslop-manager" --library "$W/lib" >"$W/nodisplay" 2>&1; then fail "it ran without a display"; fi
grep -q "no display" "$W/nodisplay" || fail "no display: $(cat "$W/nodisplay")"

if DISPLAY=":$N" timeout 400 "$B/vslop-manager" --library "$W/lib" --selftest "$SHOTS" ${ISO:+--iso "$ISO"} >"$W/log" 2>&1; then
    # GTK's own complaints are bugs of ours
    # ... but not that a system without an SVG loader (GitHub's runners have
    # no librsvg2-common) cannot draw the theme's own icons
    grep -E "(Gtk|Gdk|GLib|GObject|Pango)[A-Za-z-]*-(WARNING|CRITICAL)" "$W/log" >"$W/warn" || true
    if [ -n "$GDK_PIXBUF_MODULE_FILE" ]; then set -- "$GDK_PIXBUF_MODULE_FILE"; else set -- /usr/lib*/gdk-pixbuf-2.0/*/loaders.cache /usr/lib/*/gdk-pixbuf-2.0/*/loaders.cache; fi
    if ! cat "$@" 2>/dev/null | grep -qi svg; then
        grep -Ev "Could not load a pixbuf from /(org/gtk/libgtk/theme|com/ubuntu/themes)/.*\.svg" "$W/warn" >"$W/warn2" || true
        mv "$W/warn2" "$W/warn"
        echo "  (no SVG loader here: the GTK theme's own SVG icons not checked)"
    fi
    if [ -s "$W/warn" ]; then cat "$W/warn"; fail "GTK warnings"; fi
    tail -n 1 "$W/log"
else
    cat "$W/log"
    fail "selftest"
fi
