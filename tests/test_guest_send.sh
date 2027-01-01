#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# "Send to VirtualSlop host" in a Linux guest: `vslop-agent send --wait,
# --notify, --uri` against a running agent whose port is a pty with a fake
# host (tests/test_guest_send.py), and the file managers' entries
# (tools/guest-tools/linux/file-manager) started the way each file manager
# starts them (GLib's own launcher where python3-gi is there), with hostile
# file names, several files, a refusing host, file transfer off, no
# connection, no agent, an agent from before --wait. No desktop:
# notify-send and kdialog are stand-ins that log their arguments. ASan +
# UBSan. The installation of the entries: tests/test_guest_install.sh.
# covers: tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c tools/guest-tools/linux/file-manager/*
set -e
cd "$(dirname "$0")/.."
unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS
command -v python3 >/dev/null || { echo "SKIP: sending from a Linux guest (no python3)"; exit 0; }
B=$(pwd)/build/guest-send-test
rm -rf "$B"; mkdir -p "$B"
E=tools/guest-tools/linux/file-manager
for s in dash bash; do
    if command -v $s >/dev/null; then $s -n $E/vslop-send-script.sh || { echo "FAIL: $s -n"; exit 1; }; fi
done
if command -v shellcheck >/dev/null; then shellcheck $E/vslop-send-script.sh || { echo "FAIL: shellcheck"; exit 1; }; fi
if command -v desktop-file-validate >/dev/null; then   # Dolphin's is KDE's own kind, which it does not know
    desktop-file-validate $E/vslop-send-thunar.desktop || { echo "FAIL: desktop-file-validate"; exit 1; }
fi
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o "$B/probe" - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o "$B/vslop-agent" tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
PY=python3
if ! python3 -c 'import gi' 2>/dev/null && /usr/bin/python3 -c 'import gi' 2>/dev/null; then PY=/usr/bin/python3; fi
ASAN_OPTIONS=detect_leaks=0 $RUN $PY tests/test_guest_send.py "$B" $E
