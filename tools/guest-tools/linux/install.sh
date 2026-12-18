#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Install vslop-agent (clipboard and files with the host, vslop -agent) for
# the current user: ~/.local/bin/vslop-agent and an autostart entry for the
# desktop session. No root. Run again to update.
set -e
here=$(cd "$(dirname "$0")" && pwd)
bin="$HOME/.local/bin"
auto="${XDG_CONFIG_HOME:-$HOME/.config}/autostart"
mkdir -p "$bin" "$auto"
pkill -x vslop-agent 2>/dev/null || true
cp "$here/vslop-agent" "$bin/vslop-agent.new"
chmod 755 "$bin/vslop-agent.new"
mv -f "$bin/vslop-agent.new" "$bin/vslop-agent"
cat > "$auto/vslop-agent.desktop" <<DESK
[Desktop Entry]
Type=Application
Name=vslop guest agent
Comment=Clipboard and files with the vslop host
Exec=$bin/vslop-agent
X-GNOME-Autostart-enabled=true
NoDisplay=true
DESK
port=$(grep -l '^org.virtualslop.agent.0$' /sys/class/virtio-ports/*/name 2>/dev/null | head -n 1 || true)
if [ -z "$port" ]; then
    echo "vslop-agent installed; no agent port now (start vslop with -agent or -guest-tools)"
else
    dev=/dev/$(basename "$(dirname "$port")")
    if [ ! -r "$dev" ] || [ ! -w "$dev" ]; then
        echo "vslop-agent installed, but $dev is not readable and writable for you. As root, once:"
        echo "  echo 'KERNEL==\"vport*\", ATTR{name}==\"org.virtualslop.agent.0\", TAG+=\"uaccess\"' > /etc/udev/rules.d/70-vslop-agent.rules"
        echo "  udevadm control --reload && udevadm trigger"
        echo "(uaccess: the user at the desktop gets access, as for sound cards; other local users do not)"
    fi
    command -v xclip >/dev/null 2>&1 || command -v wl-copy >/dev/null 2>&1 || \
        echo "note: install xclip (X11) or wl-clipboard (Wayland) for the clipboard"
    nohup "$bin/vslop-agent" >/dev/null 2>&1 &
    echo "vslop-agent installed and started (log: vslop-agent's output; files land in ~/Downloads/vslop)"
fi
