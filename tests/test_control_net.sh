#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The control port and COM1 over TCP end to end, with real sockets and
# threads but no hypervisor: tests/test_control_net.c plays the guest,
# tools/vslop_ctl.py is the control port's client, and a Python socket client
# reads 200 KB from COM1 slowly (so the UART must hold the guest back) and
# checks every byte.
#  - Linux build: src/host/host_posix.c, the code vslop_kvm.c uses.
#  - CONTROL_WINE=1: also the Windows build (MinGW) under Wine, with
#    src/host/host_win.c, the code vslop.c uses. Off by default, as for the TPM
#    test: a new Wine prefix takes about 1 GB.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/control-test
mkdir -p $B
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function"
cc $CF -pthread -Isrc -o $B/test_control_net tests/test_control_net.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX

# run_net NAME COMMAND...: the guest side is COMMAND CTLPORT SERIALPORT TOKEN SECONDS
run_net() {
    NAME=$1; shift
    PORTS=$(python3 -c 'import socket
s = [socket.socket() for _ in range(2)]
for x in s: x.bind(("127.0.0.1", 0))
print(" ".join(str(x.getsockname()[1]) for x in s))')
    P1=${PORTS% *}; P2=${PORTS#* }
    TOKEN=net-test-$$-token
    LOG=$B/net-$NAME.log
    "$@" $P1 $P2 $TOKEN 90 >$LOG 2>&1 &
    PID=$!
    trap 'kill $PID 2>/dev/null || true' EXIT
    for i in $(seq 300); do grep -q ready $LOG && break; sleep 0.1; done
    fail() { echo "FAIL: control port over TCP ($NAME): $*"; cat $LOG; exit 1; }
    C="python3 tools/vslop_ctl.py 127.0.0.1:$P1 $TOKEN"
    $C text | grep -q "^NET TEST" || fail "text"
    $C keys 'hi\r' | grep -q "^OK typed 3" || fail "keys"
    $C key shift down | grep -q "^OK" || fail "key"
    # non-ASCII goes out as UTF-8 (it went as latin-1, and vslop refused it as not UTF-8)
    $C clipboard set 'ä ö €' 2>&1 | grep -q "no guest agent connected" || fail "clipboard set with UTF-8 text"
    $C screen $B/text.png | grep -q "^saved $B/text.png (png 720x400" || fail "screen in text mode"
    VSLOP_TOKEN=$TOKEN python3 tools/vslop_ctl.py 127.0.0.1:$P1 env regs | grep -q "^rip 0000000000001234" || fail "regs, token from env"
    set +e
    python3 tools/vslop_ctl.py 127.0.0.1:$P1 wrong-token help 2>/dev/null
    [ $? = 2 ] || fail "wrong token must give exit status 2"
    set -e
    printf 'help\nstat\nread b8000 4\n' | $C - >$B/many.txt || fail "commands from stdin"
    grep -q "keys STRING" $B/many.txt && grep -q "paused 0" $B/many.txt && grep -q "4e 07 45 07" $B/many.txt || fail "stdin replies"
    $C reset | grep -q "^OK reset" || fail "reset"
    $C screen $B/net.png | grep -q "^saved $B/net.png (png 64x48" || fail "screen"
    $C screen $B/net.ppm >/dev/null || fail "screen ppm"
    python3 -c 'import sys; d = open(sys.argv[1], "rb").read(); assert d[:13] == b"P6\n64 48\n255\n" and d[13:16] == bytes([255, 128, 0]), d[:20]' $B/net.ppm || fail "ppm pixels"
    head -c 8 $B/net.png | od -An -tx1 | grep -q "89 50 4e 47 0d 0a 1a 0a" || fail "png signature"
    python3 - $P2 <<'PY' || fail "serial"
import socket, sys, time
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=30)
want = bytes(((i * 2654435761) & 0xffffffff) >> 24 for i in range(200000))
got = bytearray()
while len(got) < len(want):
    d = s.recv(4096)
    if not d: raise SystemExit("closed after %d bytes" % len(got))
    got += d
    time.sleep(0.003)          # a slow client: the guest must wait for it
if bytes(got) != want:
    bad = next(i for i in range(len(want)) if got[i] != want[i])
    raise SystemExit("serial: byte %d differs" % bad)
s.sendall(b"bye\n")
PY
    wait $PID || fail "the guest side did not finish"
    trap - EXIT
    RESULT="$RESULT; $NAME: $(grep "serial: sent" $LOG | tr -d '\r')"
}

RESULT=""
run_net linux $B/test_control_net
if [ "$CONTROL_WINE" = 1 ]; then
    command -v wine >/dev/null || { echo "FAIL: CONTROL_WINE=1 but no wine"; exit 1; }
    x86_64-w64-mingw32-gcc $CF -Isrc -o $B/test_control_net.exe tests/test_control_net.c $MACHINE_SRCS $CTL_SRCS $HOST_WIN -lws2_32 -lbcrypt
    WINEDEBUG=-all; export WINEDEBUG
    run_net windows-wine wine $B/test_control_net.exe
fi
echo "PASS: control port and COM1 over real TCP sockets${RESULT}"
