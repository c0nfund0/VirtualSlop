#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/guest-agent/vslop-agent.c
# The Linux session agent's stop and single-instance rules, no hypervisor:
# its port is a pty with the fake host of tests/test_guest_install.py, its
# clipboard helpers stubs. Checks: SIGTERM stops it (exit 0, port closed)
# also while a clipboard helper hangs (the bug that kept an old agent on
# the port after an upgrade); a second agent of the same version exits 0
# and leaves the first one alone; --replace takes over; an agent whose
# program was replaced on disk (an upgrade) is taken over without
# --replace; an older holder that ignores SIGTERM is killed after 5 s.
# Only processes this test started are ever signalled.
set -e
cd "$(dirname "$0")/.."
B=$(pwd)/build/agent-instance-test
rm -rf "$B"; mkdir -p "$B/stub" "$B/home"
# the runtime folder: short, as a socket path must be (108 bytes)
RUN=$(mktemp -d "${TMPDIR:-/tmp}/vslop-agent-test.XXXXXX")
chmod 700 "$RUN"
PIDS=""
fail() { echo "FAIL: agent single instance: $*"; for f in "$B"/*.log; do [ -f "$f" ] && { echo "== $f"; cat "$f"; }; done; cleanup; exit 1; }
cleanup() { for p in $PIDS; do kill -9 "$p" 2>/dev/null || true; done; rm -rf "$RUN"; }
trap cleanup EXIT
command -v python3 >/dev/null || { echo "SKIP: agent single instance (no python3)"; exit 0; }
command -v cc >/dev/null || { echo "SKIP: agent single instance (no cc)"; exit 0; }
cc -O1 -std=gnu11 -Isrc -o "$B/agent" tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c || fail "building the agent"

python3 tests/test_guest_install.py "$B/pty" > "$B/host.log" 2>&1 &
PIDS="$PIDS $!"
for i in $(seq 50); do [ -s "$B/pty" ] && break; sleep 0.1; done
[ -s "$B/pty" ] || fail "fake host did not start"
PORT=$(cat "$B/pty")

# a clipboard helper that hangs (wl-paste waiting for focus): exec, so the
# agent's own child is the one that sleeps
printf '#!/bin/sh\nexec sleep 300\n' > "$B/stub/wl-paste"
cp "$B/stub/wl-paste" "$B/stub/wl-copy"
chmod 755 "$B/stub/"*

start() {   # start NAME BINARY [ARGS]: runs in the background, pid in $last
    n=$1 bin=$2; shift 2
    env -i PATH="$B/stub:/usr/bin:/bin" HOME="$B/home" XDG_RUNTIME_DIR="$RUN" WAYLAND_DISPLAY=w \
        "$bin" --port "$PORT" "$@" > "$B/$n.log" 2>&1 &
    last=$!
    PIDS="$PIDS $last"
}
gone() {    # gone PID SECONDS: 0 once it exited
    i=0
    while [ $i -lt $(($2 * 10)) ]; do kill -0 "$1" 2>/dev/null || return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
connected() { XDG_RUNTIME_DIR="$RUN" "$B/agent" status 2>/dev/null | grep -q "^connected"; }
wait_connected() { i=0; while [ $i -lt 50 ]; do connected && return 0; sleep 0.1; i=$((i + 1)); done; return 1; }

# 1. SIGTERM while the clipboard helper hangs: exit 0, port closed
start a "$B/agent"
A=$last
wait_connected || fail "1: not connected"
sleep 1.5   # the clipboard poll (every 1 s) is now in the hanging wl-paste
kill -TERM "$A"
gone "$A" 3 || fail "1: still running 3 s after SIGTERM"
wait "$A" && st=0 || st=$?
[ $st = 0 ] || fail "1: exit $st after SIGTERM, expected 0"
grep -q "stopping (signal)" "$B/a.log" && grep -q "port closed" "$B/a.log" || fail "1: no clean stop in the log"
grep -c "port .* open" "$B/a.log" | grep -qx 1 || fail "1: it opened the port again after SIGTERM"

# 2. a second agent, same program: it exits 0, the first one stays
rm "$B/stub/wl-paste" "$B/stub/wl-copy"   # from here on: no clipboard tool
start b "$B/agent"
A=$last
wait_connected || fail "2: not connected"
start c "$B/agent"
C=$last
gone "$C" 3 || fail "2: a second agent kept running"
wait "$C" && st=0 || st=$?
[ $st = 0 ] || fail "2: second agent exit $st, expected 0"
grep -q "already running (pid $A" "$B/c.log" || fail "2: no 'already running' message"
kill -0 "$A" 2>/dev/null || fail "2: the first agent was stopped"
grep -q "^$A\$" "$RUN/vslop-agent.lock" || fail "2: the lock file does not name the first agent"

# 3. --replace: the first one gets SIGTERM and exits, the new one connects
start d "$B/agent" --replace
D=$last
gone "$A" 3 || fail "3: --replace did not stop the first agent"
grep -q "taking over from the running agent (pid $A): --replace" "$B/d.log" || fail "3: message"
wait_connected || fail "3: the new agent did not connect"
kill -0 "$D" 2>/dev/null || fail "3: the new agent is not running"

# 4. an upgrade: the running agent's program replaced on disk (new file,
# renamed over it, as install.sh does); the new one takes over by itself
mkdir -p "$B/bin"
cp "$B/agent" "$B/bin/vslop-agent"
kill -TERM "$D"; gone "$D" 3 || fail "4: setup"
start e "$B/bin/vslop-agent"
E=$last
wait_connected || fail "4: not connected"
cp "$B/agent" "$B/bin/vslop-agent.new" && mv -f "$B/bin/vslop-agent.new" "$B/bin/vslop-agent"
start f "$B/bin/vslop-agent"
F=$last
gone "$E" 3 || fail "4: the replaced agent kept running"
grep -q "its program was replaced (an upgrade)" "$B/f.log" || fail "4: message"
wait_connected || fail "4: the new agent did not connect"
kill -TERM "$F"; gone "$F" 3 || fail "4: stop"

# 5. an older holder that ignores SIGTERM: killed after 5 s, then taken over
python3 - "$RUN/vslop-agent.lock" "$B/ready" > "$B/stubborn.log" 2>&1 <<'EOF' &
import fcntl, os, signal, sys, time
signal.signal(signal.SIGTERM, signal.SIG_IGN)
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o600)
fcntl.lockf(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
os.ftruncate(fd, 0)
os.write(fd, b"%d\n0.0.1\n0.0.1 (old)\n" % os.getpid())
open(sys.argv[2], "w").close()
time.sleep(60)
EOF
H=$!
PIDS="$PIDS $H"
for i in $(seq 50); do [ -e "$B/ready" ] && break; sleep 0.1; done
start g "$B/agent"
G=$last
gone "$H" 9 || fail "5: the stubborn holder was not killed"
grep -q "it is version 0.0.1" "$B/g.log" && grep -q "did not stop on SIGTERM; killing it" "$B/g.log" || fail "5: messages"
wait_connected || fail "5: the new agent did not connect"
kill -TERM "$G"; gone "$G" 3 || fail "5: stop"
echo "PASS: agent single instance (SIGTERM with a hanging helper, second agent exits, --replace, upgrade takes over, stubborn holder killed)"
