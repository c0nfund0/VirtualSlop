#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-gpup-early.sh - run by vslop-gpup-early.service before the login
# screen (docs/GPUP_PLAN.md 6.6). Quick only: fetches the host's --in
# folder over HvSocket (a few seconds; nothing when the host is not
# there) and applies d3d12-env-off, so a session setting that breaks the
# greeter is gone before GDM starts. Everything else stays in the late
# vslop-gpup.service.
D=/usr/local/lib/vslop-gpup
IN=/var/lib/vslop-gpup/early-in
[ -d /sys/bus/vmbus/devices ] || exit 0
modprobe hv_sock 2>/dev/null
rm -rf "$IN"
timeout 15 python3 -I "$D/vslop-hv.py" fetch "$IN" >/dev/null 2>&1 || exit 0
if [ -e "$IN/d3d12-env-off" ]; then
    rm -f /usr/lib/systemd/user-environment-generators/90-vslop-d3d12
    rm -rf /etc/systemd/user/org.gnome.Shell@wayland.service.d/vslop-d3d12.conf \
           /etc/systemd/user/org.gnome.Shell@x11.service.d/vslop-d3d12.conf
fi
rm -rf "$IN" # nothing else is needed here (and MOK.priv must not stay)
exit 0
