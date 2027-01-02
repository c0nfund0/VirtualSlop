#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Set up vslop-agent (clipboard and files with the host, vslop -agent) for
# the user running this, in their desktop session:
#   1. the clipboard tool the session needs (wl-clipboard on Wayland, xclip
#      on X11; on X11 also wmctrl, xwininfo and xprop, which list the windows for
#      seamless mode), from the distribution's packages  (root, via sudo)
#   2. a udev rule giving the user at the desktop the agent's port
#      (TAG+="uaccess", as for sound cards; other users get nothing), and
#      one that switches on a CPU added while the guest runs (vslop
#      -max-cpus), as Ubuntu's own rule does on Hyper-V and Xen     (root)
#   3. ~/.local/bin/vslop-agent (the static binary on this disc; built from
#      linux/src with cc if that does not run here) and an autostart entry
#   4. the clock service (systemd only): a root copy of the agent in
#      /usr/local/libexec/vslop-agent run as vslop-clock.service
#      (vslop-agent --clock-service): it sets the guest's clock after the
#      VM stood still (a pause, the host asleep, a snapshot load), also with
#      no one logged in, and for the desktop agent, which may not  (root)
#   5. "Send to VirtualSlop host" in the right-click menu of the file
#      managers that are here: Nemo, Dolphin and Thunar for every user
#      (files in /usr/local/share, which run the root copy of the agent;
#      root), GNOME Files and Caja, which read scripts only from the home
#      folder, for this user
#   6. Ubuntu: the VirtualSlop logo in the boot splash (vslop-logo.sh: a
#      Plymouth theme, the initramfs rebuilt; root), from the next boot. A
#      theme you chose yourself stays. Never a reason for this script to fail
#   7. starts the agent and checks that it talks to vslop
# All root steps are one sudo call (one password prompt). Run it again at
# any time: what is already in place is left alone.
#
#   sh install.sh [--no-packages] [--no-root] [--no-start] [--no-clock] [--no-send]
#                 [--no-logo | --logo] [--gpup]
#   sh install.sh --remove-send
#   sh install.sh --remove-logo
#     --no-packages  install no packages (say which are missing)
#     --no-root      no sudo at all: print the commands to run as root
#     --no-start     do not start the agent now (it starts at the next login)
#     --no-clock     no clock service (the guest's clock is then set only by
#                    NTP, or by the agent if it has CAP_SYS_TIME)
#     --no-send      no right-click entries
#     --remove-send  take the right-click entries away again, nothing else
#     --no-logo      leave the boot splash as it is
#     --logo         set the logo even over a boot splash theme of your own,
#                    or after --remove-logo
#     --remove-logo  the previous boot splash back, nothing else; later runs
#                    leave it (until --logo)
#     --gpup         also prepare the guest for the host's GPU under vslop's
#                    HCS engine (-engine hcs -gpu partition): gpup/
#                    vslop-gpup.sh setup (dkms, Microsoft's dxgkrnl driver,
#                    its boot service; needs the network, so run it under
#                    vslop's own engine; its own sudo call)
# Exit status: 0 the agent is connected (or --no-start), 1 failed,
# 2 installed but not connected (the reason is printed).
#
# VSLOP_ROOT (tests only): a folder standing in for / (etc, sys, dev).
set -u
R=${VSLOP_ROOT:-}
here=$(cd "$(dirname "$0")" && pwd)
PORT_NAME=org.virtualslop.agent.0
RULE='KERNEL=="vport*", ATTR{name}=="org.virtualslop.agent.0", TAG+="uaccess"
SUBSYSTEM=="cpu", ACTION=="add", DEVPATH=="/devices/system/cpu/cpu[0-9]*", TEST=="online", ATTR{online}!="1", ATTR{online}="1"'
RULE_FILE=/etc/udev/rules.d/70-vslop-agent.rules
SVC_BIN=/usr/local/libexec/vslop-agent/vslop-agent
UNIT_FILE=/etc/systemd/system/vslop-clock.service
# Who may hand the service the host's time: the desktop user running this
# (the clock socket is theirs, mode 0600); run as root, the user sudo came
# from; none known: root only (the RTC catch-up works without it).
CLOCK_UID=$(id -u)
[ "$CLOCK_UID" = 0 ] && CLOCK_UID=${SUDO_UID:-0}
CLOCK_USER_ARG=
[ "$CLOCK_UID" != 0 ] && CLOCK_USER_ARG=" --clock-user $CLOCK_UID"
# No network, no files but its socket in /run/vslop-agent, /dev/rtc0 read
# only, and of root's rights only setting the clock (and giving its
# socket to the desktop user: CAP_CHOWN, on a read-only system).
UNIT="[Unit]
Description=vslop guest clock: set after the VM stood still (vslop-agent --clock-service)
ConditionPathExists=/dev/rtc0

[Service]
ExecStart=$SVC_BIN --clock-service$CLOCK_USER_ARG
Restart=on-failure
RestartSec=5
RuntimeDirectory=vslop-agent
RuntimeDirectoryMode=0755
CapabilityBoundingSet=CAP_SYS_TIME CAP_CHOWN
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateNetwork=yes
RestrictAddressFamilies=AF_UNIX
DevicePolicy=closed
DeviceAllow=/dev/rtc0 r
ProtectKernelModules=yes
ProtectKernelTunables=yes
ProtectControlGroups=yes
MemoryDenyWriteExecute=yes
LockPersonality=yes

[Install]
WantedBy=multi-user.target"

say() { echo "vslop-tools: $*"; }
die() { say "$*"; exit 1; }

no_pkg=0 no_root=0 no_start=0 no_clock=0 gpup=0 no_send=0 remove_send=0 remove_logo=0
# the boot splash logo: auto (the default, set here and nowhere else), on
# (--logo) or no (--no-logo)
logo=auto
for a in "$@"; do
    case $a in
    --no-packages) no_pkg=1 ;;
    --no-root) no_root=1 ;;
    --no-start) no_start=1 ;;
    --no-clock) no_clock=1 ;;
    --no-send) no_send=1 ;;
    --remove-send) remove_send=1 ;;
    --gpup) gpup=1 ;;
    --no-logo) logo=no ;;
    --logo) logo=on ;;
    --remove-logo) remove_logo=1 ;;
    -h|--help) sed -n '2,54p' "$0"; exit 0 ;;
    *) die "unknown option $a (--no-packages, --no-root, --no-start, --no-clock, --no-send, --remove-send, --no-logo, --logo, --remove-logo, --gpup)" ;;
    esac
done
[ "$(id -u)" != 0 ] || die "run this as your own desktop user, not as root (it uses sudo for the system steps): sh $0"
[ -n "${HOME:-}" ] || die "HOME is not set"

# ---- the right-click entries (file-manager/ on this disc)
SEND_NAME="Send to VirtualSlop host"   # the script's name is the menu's text
send_dst() {   # send_dst PROGRAM: the entry's path on the system
    case $1 in
    nemo) echo /usr/local/share/nemo/actions/vslop-send.nemo_action ;;
    dolphin) echo /usr/local/share/kio/servicemenus/vslop-send-dolphin.desktop ;;
    thunar) echo /usr/local/share/Thunar/sendto/vslop-send-thunar.desktop ;;
    esac
}
send_script_dir() {   # where GNOME Files and Caja look for this user's scripts
    case $1 in
    nautilus) echo "${XDG_DATA_HOME:-$HOME/.local/share}/nautilus/scripts" ;;
    caja) echo "${XDG_CONFIG_HOME:-$HOME/.config}/caja/scripts" ;;
    esac
}
LOGO_SH=$here/vslop-logo.sh
LOGO_PNG=$here/vslop-logo.png
if [ $remove_logo = 1 ]; then
    if [ $no_root = 1 ] || ! command -v sudo >/dev/null 2>&1; then
        say "as root, run:"
        echo "  sh '$LOGO_SH' off"
    else
        say "removing the boot splash logo needs root; asking sudo"
        sudo env ${R:+VSLOP_ROOT="$R"} sh "$LOGO_SH" off || die "removing the boot splash logo did not finish (see above)"
    fi
    [ $remove_send = 1 ] || exit 0
fi
if [ $remove_send = 1 ]; then
    for p in nautilus caja; do
        f="$(send_script_dir $p)/$SEND_NAME"
        [ -f "$f" ] || [ -L "$f" ] || continue
        rm -f "$f" || die "cannot remove $f"
        say "removed $f"
    done
    set --
    for p in nemo dolphin thunar; do
        [ -f "$R$(send_dst $p)" ] && set -- "$@" "$R$(send_dst $p)"
    done
    # the root copy of the agent stays while the clock service runs it
    [ -f "$R$SVC_BIN" ] && [ ! -f "$R$UNIT_FILE" ] && set -- "$@" "$R$SVC_BIN"
    if [ $# = 0 ]; then say "no right-click entries left"; exit 0; fi
    if [ $no_root = 1 ] || ! command -v sudo >/dev/null 2>&1; then
        say "as root, run:"
        echo "  rm -f $*"
        exit 0
    fi
    say "removing $* needs root; asking sudo"
    sudo rm -f "$@" || die "not removed"
    exit 0
fi

# ---- what is there
port_dev=""
for f in "$R"/sys/class/virtio-ports/*/name; do
    [ -r "$f" ] || continue
    if [ "$(cat "$f" 2>/dev/null)" = "$PORT_NAME" ]; then
        port_dev="$R/dev/$(basename "$(dirname "$f")")"
        break
    fi
done

session=${XDG_SESSION_TYPE:-}
if [ "$session" != wayland ] && [ "$session" != x11 ]; then
    if [ -n "${WAYLAND_DISPLAY:-}" ]; then session=wayland
    elif [ -n "${DISPLAY:-}" ]; then session=x11
    else session=none
    fi
fi
want=""
case $session in
wayland) command -v wl-copy >/dev/null 2>&1 && command -v wl-paste >/dev/null 2>&1 || want="wl-clipboard" ;;
x11) command -v xclip >/dev/null 2>&1 || want="xclip" ;;
esac
# seamless mode (docs/SEAMLESS_DESIGN.md): X11 only, the packages of xwininfo
# and xprop differ per distribution (set below, once the package manager is known)
want_win=""
case $session in
x11) command -v wmctrl >/dev/null 2>&1 || want_win="wmctrl"
     command -v xwininfo >/dev/null 2>&1 || want_win="$want_win XWININFO"
     command -v xprop >/dev/null 2>&1 || want_win="$want_win XPROP" ;;
esac
case $session in
x11) ;;
*)   # not run from the desktop (ssh, a console): whatever it turns out to be
    command -v wl-copy >/dev/null 2>&1 || want="wl-clipboard"
    command -v xclip >/dev/null 2>&1 || want="$want xclip" ;;
esac
want=${want# }
if [ -n "$want" ]; then say "desktop session: $session; clipboard tools missing: $want"
else say "desktop session: $session; clipboard tools present"
fi

pm=""
for p in apt-get dnf zypper pacman apk; do
    if command -v $p >/dev/null 2>&1; then pm=$p; break; fi
done
case $pm in
apt-get) xwi=x11-utils; xpr=x11-utils ;;
dnf) xwi=xwininfo; xpr=xprop ;;
zypper) xwi=xwininfo; xpr=xprop ;;
pacman) xwi=xorg-xwininfo; xpr=xorg-xprop ;;
*) xwi=xwininfo; xpr=xprop ;;
esac
want_win=$(echo "$want_win" | sed "s/XWININFO/$xwi/; s/XPROP/$xpr/; s/x11-utils x11-utils/x11-utils/; s/^ //")
if [ -n "$want_win" ]; then
    say "seamless mode needs: $want_win"
    want="${want:+$want }$want_win"
fi
pm_cmd() {
    case $pm in
    apt-get) echo "apt-get install -y $*" ;;
    dnf) echo "dnf install -y $*" ;;
    zypper) echo "zypper --non-interactive install $*" ;;
    pacman) echo "pacman -S --needed --noconfirm $*" ;;
    apk) echo "apk add $*" ;;
    *) echo "(your package manager) install $*" ;;
    esac
}

need_rule=1
[ "$(cat "$R$RULE_FILE" 2>/dev/null)" = "$RULE" ] && need_rule=0
pkgs=""
[ $no_pkg = 0 ] && pkgs=$want
[ $no_pkg = 1 ] && [ -n "$want" ] && say "not installing packages (--no-packages); the clipboard needs: $want"

# ---- the program
bin="$HOME/.local/bin"
auto="${XDG_CONFIG_HOME:-$HOME/.config}/autostart"
mkdir -p "$bin" "$auto" || die "cannot create $bin or $auto"
new="$bin/vslop-agent.new"
rm -f "$new"
ok=0
if [ -f "$here/vslop-agent" ] && cp "$here/vslop-agent" "$new" && chmod 755 "$new" && "$new" --version >/dev/null 2>&1; then
    ok=1
    say "using the prebuilt agent ($("$new" --version 2>/dev/null))"
else
    rm -f "$new"
    if [ -f "$here/vslop-agent" ]; then say "the prebuilt agent does not run here; building it from source"
    else say "no prebuilt agent on the disc; building it from source"; fi
    cc=""
    for c in cc gcc clang; do
        if command -v $c >/dev/null 2>&1; then cc=$c; break; fi
    done
    if [ ! -f "$here/src/vslop-agent.c" ]; then
        say "no source either ($here/src)"
    elif [ -z "$cc" ]; then
        say "no C compiler: install one ($(pm_cmd gcc)) and run this again"
    elif $cc -O2 -std=gnu11 -I"$here/src" -o "$new" "$here/src/vslop-agent.c" "$here/src/agent_proto.c" && "$new" --version >/dev/null 2>&1; then
        ok=1
        say "built with $cc"
    else
        say "building with $cc failed (see above)"
    fi
fi
[ $ok = 1 ] || { rm -f "$new"; die "vslop-agent not installed"; }
pkill -x -u "$(id -u)" vslop-agent 2>/dev/null && sleep 0.5
mv -f "$new" "$bin/vslop-agent" || die "cannot write $bin/vslop-agent"
cat > "$auto/vslop-agent.desktop" <<DESK || die "cannot write $auto/vslop-agent.desktop"
[Desktop Entry]
Type=Application
Name=vslop guest agent
Comment=Clipboard and files with the vslop host
Exec=$bin/vslop-agent
X-GNOME-Autostart-enabled=true
NoDisplay=true
DESK
say "installed $bin/vslop-agent; it starts at every desktop login"

# ---- the right-click entries of GNOME Files and Caja: this user's scripts
if [ $no_send = 0 ]; then
    for p in nautilus caja; do
        command -v $p >/dev/null 2>&1 || continue
        d=$(send_script_dir $p)
        # a new file renamed over the old one: a link there is not followed
        if mkdir -p "$d" && rm -f "$d/.vslop-send.new" && cp "$here/file-manager/vslop-send-script.sh" "$d/.vslop-send.new" &&
           chmod 755 "$d/.vslop-send.new" && mv -f "$d/.vslop-send.new" "$d/$SEND_NAME"; then
            say "$p: right-click > Scripts > $SEND_NAME (for this user)"
        else
            say "$p: cannot write \"$d/$SEND_NAME\": no right-click entry"
        fi
    done
fi

# ---- the root steps, in one sudo call
# shellcheck disable=SC2016  # expanded by the root shell, not here
ROOT_SCRIPT='
R=$1 pm=$2 rule=$3 rule_file=$4 bin_from=$5 svc_bin=$6 unit=$7 unit_file=$8
logo_sh=$9 logo_png=${10} logo_force=${11}; shift 11
rc=0
# right-click entries: pairs of file and place, up to "--"
while [ "$1" != -- ]; do
    echo "vslop-tools: writing $2"
    mkdir -p "$R${2%/*}" && cp "$1" "$R$2.new" && chmod 644 "$R$2.new" && mv -f "$R$2.new" "$R$2" || rc=1
    shift 2
done
shift
if [ $# -gt 0 ]; then
    echo "vslop-tools: installing $* with $pm"
    case $pm in
    apt-get) DEBIAN_FRONTEND=noninteractive apt-get install -y "$@" ||
             { DEBIAN_FRONTEND=noninteractive apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y "$@"; } || rc=1 ;;
    dnf) dnf install -y "$@" || rc=1 ;;
    zypper) zypper --non-interactive install "$@" || rc=1 ;;
    pacman) pacman -S --needed --noconfirm "$@" || rc=1 ;;
    apk) apk add "$@" || rc=1 ;;
    *) echo "vslop-tools: no known package manager: install $* yourself"; rc=1 ;;
    esac
fi
if [ -n "$rule" ]; then
    echo "vslop-tools: writing $rule_file"
    mkdir -p "$R${rule_file%/*}" && printf "%s\n" "$rule" > "$R$rule_file" || rc=1
    udevadm control --reload || rc=1
    udevadm trigger --action=change --subsystem-match=virtio-ports || rc=1
    udevadm trigger --action=add --subsystem-match=cpu || rc=1
fi
if [ -n "$bin_from" ]; then
    echo "vslop-tools: installing $svc_bin"
    mkdir -p "$R${svc_bin%/*}" && cp "$bin_from" "$R$svc_bin.new" && chmod 755 "$R$svc_bin.new" && mv -f "$R$svc_bin.new" "$R$svc_bin" || exit 1
fi
if [ -n "$unit" ]; then
    echo "vslop-tools: installing the clock service ($unit_file)"
    if mkdir -p "$R${unit_file%/*}" && printf "%s\n" "$unit" > "$R$unit_file"; then
        systemctl daemon-reload && systemctl enable vslop-clock.service && systemctl restart vslop-clock.service || rc=1
    else
        rc=1
    fi
fi
# the boot splash last, and never a failure (it says why itself)
if [ -n "$logo_sh" ]; then
    VSLOP_ROOT="$R" sh "$logo_sh" on "$logo_png" $logo_force || true
fi
exit $rc
'
root_rule=""
[ $need_rule = 1 ] && root_rule=$RULE
# the clock service: where systemd runs; again only when the program or the
# unit changed
svc_from="" bin_from="" new_unit=""
if [ $no_clock = 1 ]; then
    say "no clock service (--no-clock)"
elif [ ! -d "$R/run/systemd/system" ]; then
    say "no systemd here: no clock service (the guest's clock follows NTP only)"
elif cmp -s "$bin/vslop-agent" "$R$SVC_BIN" && [ "$(cat "$R$UNIT_FILE" 2>/dev/null)" = "$UNIT" ]; then
    say "clock service already in place"
else
    svc_from=$bin/vslop-agent bin_from=$svc_from new_unit=$UNIT
fi
# the right-click entries every user gets; they run the same root copy
sends=""
if [ $no_send = 0 ]; then
    for p in nemo dolphin thunar; do
        command -v $p >/dev/null 2>&1 || continue
        d=$(send_dst $p)
        cmp -s "$bin/vslop-agent" "$R$SVC_BIN" || bin_from=$bin/vslop-agent
        cmp -s "$here/file-manager/${d##*/}" "$R$d" || sends="$sends $p"
        case $p in
        nemo) say "nemo: right-click > $SEND_NAME" ;;
        dolphin) say "dolphin: right-click > $SEND_NAME (KDE Frameworks 5.85 or later)" ;;
        thunar) say "thunar: right-click > Send To > VirtualSlop host" ;;
        esac
    done
    command -v notify-send >/dev/null 2>&1 || command -v kdialog >/dev/null 2>&1 ||
        say "no notify-send here: the right-click entry sends, but cannot say how it went (package libnotify-bin or libnotify)"
fi
# the boot splash: asked first without root, so that sudo is only for a change
logo_run="" logo_force=""
[ $logo = on ] && logo_force=--force
if [ $logo != no ]; then
    if [ ! -f "$LOGO_SH" ]; then
        say "no vslop-logo.sh on this disc: boot splash not changed"
    elif VSLOP_ROOT="$R" sh "$LOGO_SH" check "$LOGO_PNG" $logo_force; then
        logo_run=$LOGO_SH
    fi
fi
steps="${logo_run:+the boot splash logo, }${pkgs:+packages ($pkgs), }${root_rule:+the udev rules for the agent port and added CPUs, }${svc_from:+the clock service, }${sends:+right-click entries ($SEND_NAME), }"
[ -n "$bin_from" ] && [ -z "$svc_from$sends" ] && steps="${steps}the agent's root copy, "
if [ -n "$steps" ]; then
    if [ $no_root = 0 ] && command -v sudo >/dev/null 2>&1; then
        say "system steps need root: ${steps%, }; asking sudo"
        set -- --
        for p in $sends; do d=$(send_dst "$p"); set -- "$here/file-manager/${d##*/}" "$d" "$@"; done
        # shellcheck disable=SC2086  # $pkgs: one word per package
        if ! sudo sh -c "$ROOT_SCRIPT" vslop-install "$R" "$pm" "$root_rule" "$RULE_FILE" "$bin_from" "$SVC_BIN" "$new_unit" "$UNIT_FILE" \
            "$logo_run" "$LOGO_PNG" "$logo_force" "$@" $pkgs; then
            say "a system step failed (see above); the rest goes on"
        fi
    else
        if [ $no_root = 1 ]; then say "not using sudo (--no-root). As root, run:"; else say "no sudo here. As root, run:"; fi
        [ -n "$pkgs" ] && echo "  $(pm_cmd "$pkgs")"
        if [ -n "$root_rule" ]; then
            echo "  echo '$RULE' > $RULE_FILE"
            echo "  udevadm control --reload"
            echo "  udevadm trigger --action=change --subsystem-match=virtio-ports"
            echo "  udevadm trigger --action=add --subsystem-match=cpu"
        fi
        [ -n "$bin_from" ] && echo "  install -D -m 755 $bin_from $SVC_BIN"
        [ -n "$logo_run" ] && echo "  sh '$LOGO_SH' on '$LOGO_PNG' $logo_force"
        for p in $sends; do d=$(send_dst "$p"); echo "  install -D -m 644 '$here/file-manager/${d##*/}' $d"; done
        if [ -n "$svc_from" ]; then
            echo "  systemctl daemon-reload; systemctl enable --now vslop-clock.service"
            echo "  with $UNIT_FILE (written before the systemctl lines) holding:"
            printf '%s\n' "$UNIT" | sed 's/^/    /'
        fi
    fi
fi
[ -z "$root_rule" ] && say "udev rules already in place"
if [ $gpup = 1 ]; then
    if [ $no_root = 0 ] && command -v sudo >/dev/null 2>&1; then
        say "GPU partition setup (gpup/vslop-gpup.sh setup) needs root; asking sudo"
        sudo env ${R:+VSLOP_ROOT="$R"} sh "$here/gpup/vslop-gpup.sh" setup || say "the GPU partition setup failed (see above); the rest goes on"
    else
        say "GPU partition setup: as root, run:"
        echo "  sh $here/gpup/vslop-gpup.sh setup"
    fi
fi

# ---- the port and the check
if [ -z "$port_dev" ]; then
    say "NOT CONNECTED: this VM has no agent port. vslop was started without -agent:"
    say "  shut the guest down and start vslop with -agent (or -guest-tools, which adds it);"
    say "  the agent then connects by itself at the next login."
    exit 2
fi
if [ ! -r "$port_dev" ] || [ ! -w "$port_dev" ]; then
    say "NOT CONNECTED: $port_dev is not readable and writable for you."
    if [ "$(cat "$R$RULE_FILE" 2>/dev/null)" = "$RULE" ]; then
        say "  the udev rule is in place; it applies to the user logged in at the desktop:"
        say "  log out and in again (or run this from the desktop's terminal, not over ssh)."
    else
        say "  the udev rule is missing: run the root commands above, then this again."
    fi
    exit 2
fi
if [ $no_start = 1 ]; then
    say "not starting it now (--no-start)"
    exit 0
fi
if [ "$session" = none ]; then
    say "not started now: no desktop session here (the clipboard needs one);"
    say "  it starts at your next desktop login, or run vslop-agent & in the desktop's terminal."
    exit 0
fi
log="${XDG_STATE_HOME:-$HOME/.local/state}/vslop-agent.log"
mkdir -p "$(dirname "$log")"
if [ -n "$R" ]; then   # tests: the fake root's port, not the one the agent would find
    nohup "$bin/vslop-agent" --port "$port_dev" >"$log" 2>&1 </dev/null &
else
    nohup "$bin/vslop-agent" >"$log" 2>&1 </dev/null &
fi
st=""
i=0
while [ $i -lt 20 ]; do
    sleep 0.5
    st=$("$bin/vslop-agent" status 2>&1) && { say "agent started: $st"; break; }
    [ $? = 1 ] && st="it exited (see its log)"
    st=$(echo "$st" | head -n 1)
    i=$((i + 1))
done
if [ $i -ge 20 ]; then
    say "NOT CONNECTED after 10 s: ${st:-no answer}"
    say "  its log: $log"
    exit 2
fi
case $st in
*"clipboard: none"*) say "the clipboard is off: ${want:-a clipboard tool} is missing (see above); files work" ;;
*) say "copy and paste works both ways now" ;;
esac
say "files from the host land in ~/Downloads/vslop;"
say "  send files to the host with a right-click (above) or: vslop-agent send FILE...;"
say "  both need file transfer on for this VM (off by default; Settings, Shared folders, Drag and drop)"
exit 0
