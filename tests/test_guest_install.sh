#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The guest tools disc's tools/guest-tools/linux/install.sh in a fake root
# and HOME: sudo, apt-get, udevadm and pkill are stubs that log their
# arguments (nothing touches the real system), the agent's port is a pty
# with a small fake host on the other end (tests/test_guest_install.py)
# that answers the agent's hello. Checks: one sudo call installs
# wl-clipboard (Wayland session) and writes the exact udev rule, then
# reloads and triggers udev; the agent starts, prefers wl-clipboard on
# Wayland, and "vslop-agent status" reports it connected; a second run
# changes nothing; no port -> exit 2 with the fix; --no-root prints the
# root commands; a prebuilt binary that does not run -> built from linux/src.
# The clock service (systemd: a fake /run/systemd/system, systemctl a
# stub): the agent copied to /usr/local/libexec/vslop-agent, the unit
# written and enabled in the same sudo call, left alone the second time,
# --no-clock and no systemd: none.
# The file managers' "Send to VirtualSlop host" (sections 1 to 5 run with
# --no-send: this machine may have any of them; 6 has stand-ins for all
# five): each in its place, the root copy of the agent they run, a second
# run, an update, --no-root, one file manager only, --remove-send. What
# the entries do: tests/test_guest_send.sh.
set -e
cd "$(dirname "$0")/.."
B=$(pwd)/build/guest-install-test
rm -rf "$B"; mkdir -p "$B"
fail() { echo "FAIL: guest tools install.sh: $*"; [ -f "$B/out" ] && cat "$B/out"; cleanup; exit 1; }
cleanup() {
    pkill -f "$B/home/.local/bin/vslop-agent" 2>/dev/null || true
    [ -n "${HOSTPID:-}" ] && kill "$HOSTPID" 2>/dev/null || true
}
trap cleanup EXIT
command -v python3 >/dev/null || { echo "SKIP: guest tools install.sh (no python3)"; exit 0; }

for s in dash bash; do
    if command -v $s >/dev/null; then $s -n tools/guest-tools/linux/install.sh || fail "$s -n"; fi
done
if command -v shellcheck >/dev/null; then
    shellcheck -s sh tools/guest-tools/linux/install.sh || fail "shellcheck"
fi

# The disc, as tools/make_guest_tools.py lays it out
D=$B/disc/linux
mkdir -p "$D/src/ctl"
cp tools/guest-tools/linux/install.sh "$D/"
mkdir "$D/file-manager"
for f in tools/guest-tools/linux/file-manager/*; do cat "$f" > "$D/file-manager/${f##*/}"; done   # no executable bit, as on some mounts
# the starter in the disc's root hands over, options and all, from any folder
mkdir -p "$B/a disc" && cp tools/guest-tools/install.sh "$B/a disc/" && cp -r "$D" "$B/a disc/"
[ "$(cd / && sh "$B/a disc/install.sh" --help)" = "$(sh "$D/install.sh" --help)" ] || fail "install.sh in the disc's root"
cp tools/guest-agent/vslop-agent.c tools/guest-agent/winlist_x11.h tools/guest-agent/clip_x11.h src/ctl/agent_proto.c "$D/src/"
cp src/ctl/agent_proto.h "$D/src/ctl/"
cp src/version.h "$D/src/"
cc -O1 -std=gnu11 -Isrc -o "$D/vslop-agent" tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c || fail "building the agent"

# Stubs
S=$B/stub
mkdir -p "$S"
cat > "$S/sudo" <<'EOF'
#!/bin/sh
echo "sudo $*" >> "$STUBLOG"
exec "$@"
EOF
cat > "$S/apt-get" <<'EOF'
#!/bin/sh
echo "apt-get $*" >> "$STUBLOG"
for p in "$@"; do
    case $p in wl-clipboard) for t in wl-copy wl-paste; do printf '#!/bin/sh\nexit 0\n' > "$STUBDIR/$t"; chmod 755 "$STUBDIR/$t"; done ;; esac
done
EOF
cat > "$S/udevadm" <<'EOF'
#!/bin/sh
echo "udevadm $*" >> "$STUBLOG"
EOF
cat > "$S/systemctl" <<'EOF'
#!/bin/sh
echo "systemctl $*" >> "$STUBLOG"
EOF
cat > "$S/pkill" <<'EOF'
#!/bin/sh
echo "pkill $*" >> "$STUBLOG"
exit 1
EOF
printf '#!/bin/sh\nexit 0\n' > "$S/xclip"   # there on some hosts only: only wl-clipboard is to be missing
chmod 755 "$S"/*
for p in dnf zypper pacman apk; do command -v $p >/dev/null && fail "the test assumes apt-get, but $p is here"; done

R=$B/root
mkdir -p "$R/sys/class/virtio-ports/vport1p1" "$R/dev" "$B/home" "$B/run" "$R/run/systemd/system"
chmod 700 "$B/run"
echo org.virtualslop.agent.0 > "$R/sys/class/virtio-ports/vport1p1/name"

python3 tests/test_guest_install.py "$B/pty" > "$B/host.log" 2>&1 &
HOSTPID=$!
for i in $(seq 50); do [ -s "$B/pty" ] && break; sleep 0.1; done
[ -s "$B/pty" ] || fail "fake host did not start"
ln -s "$(cat "$B/pty")" "$R/dev/vport1p1"

SEND=--no-send
run() {   # run [ARGS]: install.sh with the stubs; output in $B/out, status in $rc
    : > "$B/stub.log"
    set +e
    env -i PATH="${RPATH:-$S:/usr/bin:/bin}" HOME="$B/home" XDG_RUNTIME_DIR="$B/run" XDG_SESSION_TYPE=wayland \
        WAYLAND_DISPLAY=wayland-test STUBLOG="$B/stub.log" STUBDIR="$S" VSLOP_ROOT="$R" \
        sh "$D/install.sh" $SEND "$@" > "$B/out" 2>&1
    rc=$?
    set -e
}
rule='KERNEL=="vport*", ATTR{name}=="org.virtualslop.agent.0", TAG+="uaccess"
SUBSYSTEM=="cpu", ACTION=="add", DEVPATH=="/devices/system/cpu/cpu[0-9]*", TEST=="online", ATTR{online}!="1", ATTR{online}="1"'

# 1. first run: packages, rule, agent, connected
run
[ $rc = 0 ] || fail "first run: exit $rc"
[ "$(grep -c '^sudo ' "$B/stub.log")" = 1 ] || fail "one sudo call expected"
grep -q '^apt-get install -y wl-clipboard$' "$B/stub.log" || fail "wl-clipboard not installed"
grep -q '^udevadm control --reload$' "$B/stub.log" || fail "udev not reloaded"
grep -q '^udevadm trigger --action=change --subsystem-match=virtio-ports$' "$B/stub.log" || fail "udev trigger"
grep -q '^udevadm trigger --action=add --subsystem-match=cpu$' "$B/stub.log" || fail "udev trigger for added CPUs"
[ "$(cat "$R/etc/udev/rules.d/70-vslop-agent.rules")" = "$rule" ] || fail "the udev rule"
[ -x "$B/home/.local/bin/vslop-agent" ] || fail "agent not in ~/.local/bin"
grep -q "^Exec=$B/home/.local/bin/vslop-agent" "$B/home/.config/autostart/vslop-agent.desktop" || fail "autostart entry"
grep -q "agent started: connected to the host (clipboard: wayland)" "$B/out" || fail "not reported connected with wl-clipboard"
XDG_RUNTIME_DIR="$B/run" "$B/home/.local/bin/vslop-agent" status | grep -q "^connected" || fail "status"
cmp -s "$B/home/.local/bin/vslop-agent" "$R/usr/local/libexec/vslop-agent/vslop-agent" || fail "clock service: the agent not copied"
grep -qx "ExecStart=/usr/local/libexec/vslop-agent/vslop-agent --clock-service --clock-user $(id -u)" "$R/etc/systemd/system/vslop-clock.service" &&
    grep -qx "CapabilityBoundingSet=CAP_SYS_TIME CAP_CHOWN" "$R/etc/systemd/system/vslop-clock.service" || fail "clock service: the unit"
grep -q '^systemctl daemon-reload$' "$B/stub.log" && grep -q '^systemctl enable vslop-clock.service$' "$B/stub.log" &&
    grep -q '^systemctl restart vslop-clock.service$' "$B/stub.log" || fail "clock service: not enabled and started"

# 2. again: nothing for root to do
pkill -f "$B/home/.local/bin/vslop-agent" || true
sleep 0.3
run
[ $rc = 0 ] || fail "second run: exit $rc"
grep -q '^sudo ' "$B/stub.log" && fail "second run asked sudo again"
grep -q "udev rules already in place" "$B/out" || fail "second run: rule"
grep -q "clock service already in place" "$B/out" && ! grep -q '^systemctl' "$B/stub.log" || fail "second run: clock service"
grep -q "agent started: connected" "$B/out" || fail "second run: not connected"
pkill -f "$B/home/.local/bin/vslop-agent" || true

# 2b. --no-clock, and no systemd: no clock service, no sudo for it
rm -rf "$R/etc/systemd" "$R/usr/local/libexec"
run --no-clock --no-start
grep -q '^sudo ' "$B/stub.log" && fail "--no-clock asked sudo"
[ -e "$R/etc/systemd/system/vslop-clock.service" ] && fail "--no-clock wrote the unit"
grep -q "no clock service (--no-clock)" "$B/out" || fail "--no-clock: message"
mv "$R/run/systemd" "$B/systemd.off"
run --no-start
grep -q '^sudo ' "$B/stub.log" && fail "no systemd: asked sudo"
grep -q "no systemd here: no clock service" "$B/out" || fail "no systemd: message"
mv "$B/systemd.off" "$R/run/systemd"

# 3. no port in this VM
mv "$R/sys/class/virtio-ports/vport1p1" "$B/vport1p1.off"
run
[ $rc = 2 ] || fail "no port: exit $rc, expected 2"
grep -q "no agent port" "$B/out" && grep -q -- "-agent" "$B/out" || fail "no port: message"
mv "$B/vport1p1.off" "$R/sys/class/virtio-ports/vport1p1"

# 4. --no-root with the rule missing: the commands are printed, no sudo
rm "$R/etc/udev/rules.d/70-vslop-agent.rules"; rm -rf "$R/etc/systemd" "$R/usr/local/libexec"
run --no-root --no-start
grep -q '^sudo ' "$B/stub.log" && fail "--no-root used sudo"
case $(cat "$B/out") in *"echo '$rule' > /etc/udev/rules.d/70-vslop-agent.rules"*) ;; *) fail "--no-root: rule command" ;; esac
grep -q "udevadm trigger --action=change --subsystem-match=virtio-ports" "$B/out" || fail "--no-root: trigger command"
grep -q "install -D -m 755 .*/vslop-agent /usr/local/libexec/vslop-agent/vslop-agent" "$B/out" &&
    grep -q "^    ExecStart=/usr/local/libexec/vslop-agent/vslop-agent --clock-service --clock-user $(id -u)" "$B/out" || fail "--no-root: clock service commands"

# 5. a prebuilt agent that does not run here: built from linux/src
if command -v cc >/dev/null; then
    printf '#!/bin/sh\nexit 126\n' > "$D/vslop-agent"
    run --no-start
    grep -q "does not run here; building it from source" "$B/out" && grep -q "built with" "$B/out" || fail "build from source"
    "$B/home/.local/bin/vslop-agent" --version | grep -q "^vslop-agent " || fail "built agent"
fi

# 6. the file managers' entries
grep -q 'nautilus\|right-click >' "$B/out" && fail "--no-send: an entry"
SEND=
E=$B/disc/linux/file-manager
L=$R/usr/local/share
NEMO=$L/nemo/actions/vslop-send.nemo_action
KDE=$L/kio/servicemenus/vslop-send-dolphin.desktop
THUNAR=$L/Thunar/sendto/vslop-send-thunar.desktop
NAUT="$B/home/.local/share/nautilus/scripts/Send to VirtualSlop host"
CAJA="$B/home/.config/caja/scripts/Send to VirtualSlop host"
ROOTBIN=$R/usr/local/libexec/vslop-agent/vslop-agent
entries_ok() {
    cmp -s "$E/vslop-send.nemo_action" "$NEMO" && cmp -s "$E/vslop-send-dolphin.desktop" "$KDE" &&
        cmp -s "$E/vslop-send-thunar.desktop" "$THUNAR" && cmp -s "$E/vslop-send-script.sh" "$NAUT" &&
        cmp -s "$E/vslop-send-script.sh" "$CAJA" && [ -x "$NAUT" ] && [ -x "$CAJA" ] &&
        cmp -s "$B/home/.local/bin/vslop-agent" "$ROOTBIN"
}
# PATH with stand-ins for the programs looked for, and not this machine's own
T=$B/tools; mkdir -p "$T"
for d in /bin /usr/bin; do
    for f in "$d"/*; do
        case ${f##*/} in nautilus|caja|nemo|dolphin|thunar|notify-send|kdialog|sudo|apt-get|udevadm|systemctl|pkill) continue ;; esac
        [ -L "$T/${f##*/}" ] || ln -s "$f" "$T/${f##*/}"
    done
done
RPATH=$S:$T
for p in nautilus caja nemo dolphin thunar notify-send; do printf '#!/bin/sh\necho "$0 run" >> "$STUBLOG"\n' > "$S/$p"; chmod 755 "$S/$p"; done
rm -rf "$R/etc" "$R/usr"
run --no-root --no-start
grep -q '^sudo ' "$B/stub.log" && fail "entries, --no-root: sudo"
[ -e "$L" ] && fail "entries, --no-root: wrote system files"
for f in "$NEMO" "$KDE" "$THUNAR"; do
    grep -qF "install -D -m 644 '$E/${f##*/}' ${f#"$R"}" "$B/out" || fail "entries, --no-root: no command for $f"
done
grep -q "install -D -m 755 .*/vslop-agent /usr/local/libexec/vslop-agent/vslop-agent" "$B/out" || fail "entries, --no-root: the agent's root copy"
[ -x "$NAUT" ] && [ -x "$CAJA" ] || fail "entries, --no-root: this user's scripts"
# a link where the script goes is replaced, not followed
echo mine > "$B/mine"; rm "$NAUT"; ln -s "$B/mine" "$NAUT"
echo "my own" > "$(dirname "$NAUT")/other"
run --no-start
[ "$(grep -c '^sudo ' "$B/stub.log")" = 1 ] || fail "entries: one sudo call expected"
entries_ok || fail "entries: not in place"
[ "$(cat "$B/mine")" = mine ] && [ ! -L "$NAUT" ] || fail "entries: a link was followed"
[ -f "$R/etc/systemd/system/vslop-clock.service" ] || fail "entries: the clock service is missing"
grep -q ' run$' "$B/stub.log" && fail "entries: a file manager or notify-send was started"
find "$R" "$B/home" -name '*.new' | grep . && fail "entries: a temporary file is left"
run --no-start   # again: nothing to do
grep -q '^sudo ' "$B/stub.log" && fail "entries: the second run asked sudo"
entries_ok || fail "entries: after the second run"
echo "# newer" >> "$E/vslop-send-thunar.desktop"; echo "# newer" >> "$E/vslop-send-script.sh"   # a newer disc
run --no-start
[ "$(grep -c '^sudo ' "$B/stub.log")" = 1 ] && entries_ok || fail "entries: not updated"
# taken away: these, and nothing else
echo theirs > "$L/Thunar/sendto/theirs.desktop"
run --remove-send
[ $rc = 0 ] || fail "--remove-send: exit $rc"
for f in "$NEMO" "$KDE" "$THUNAR" "$NAUT" "$CAJA"; do [ -e "$f" ] && fail "--remove-send left $f"; done
[ -f "$L/Thunar/sendto/theirs.desktop" ] && [ -f "$(dirname "$NAUT")/other" ] && [ -x "$B/home/.local/bin/vslop-agent" ] &&
    [ -f "$ROOTBIN" ] && [ -f "$R/etc/systemd/system/vslop-clock.service" ] || fail "--remove-send took more than the entries"
run --remove-send
[ $rc = 0 ] && ! grep -q '^sudo ' "$B/stub.log" || fail "--remove-send again"
# Xfce only, no clock service, no notify-send: the root copy is the entry's alone
rm "$S/nautilus" "$S/caja" "$S/nemo" "$S/dolphin" "$S/notify-send"; rm -rf "$R/usr" "$R/etc/systemd"
run --no-clock --no-start
cmp -s "$E/vslop-send-thunar.desktop" "$THUNAR" && [ -x "$ROOTBIN" ] || fail "Thunar only: not in place"
[ ! -e "$NEMO" ] && [ ! -e "$KDE" ] && [ ! -e "$NAUT" ] && [ ! -e "$CAJA" ] || fail "Thunar only: other entries"
grep -q "no notify-send here" "$B/out" || fail "no notify-send: not said"
grep -q '^systemctl' "$B/stub.log" && fail "Thunar only: --no-clock touched the service"
run --remove-send
[ ! -e "$ROOTBIN" ] && [ ! -e "$THUNAR" ] || fail "--remove-send without the clock service: the root copy is left"
echo "PASS: guest tools install.sh (packages, udev rule, clock service, start + status, idempotent, --no-clock, no systemd, no port, --no-root, build from source, the file managers' entries)"
