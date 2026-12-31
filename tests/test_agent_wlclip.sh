#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/guest-agent/vslop-agent.c tools/guest-agent/clip_x11.h
# vslop-agent's clipboard on Wayland (tests/test_agent_wlclip.py): on a
# compositor without data-control (GNOME) wl-paste, which opens a window
# there, is never started; copies reach the host through XWayland, and the
# host's text the guest, also after XWayland went away and came back. With
# data-control wl-paste is polled. Made-up compositor, X server, host and
# wl-clipboard: no desktop is needed or touched.
set -e
cd "$(dirname "$0")/.."
unset DISPLAY WAYLAND_DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS
command -v python3 >/dev/null || { echo "SKIP: agent clipboard on Wayland (no python3)"; exit 0; }
B=build/agent-wlclip-test
rm -rf $B; mkdir -p $B
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc \
    -o $B/vslop-agent tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c
# a short path: a Unix socket's is at most 107 bytes
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
python3 tests/test_agent_wlclip.py "$PWD/$B/vslop-agent" "$T" || { echo "FAIL: agent clipboard on Wayland"; exit 1; }
