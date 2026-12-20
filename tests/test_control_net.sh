#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The control port and COM1 over TCP and local pipes (AF_UNIX; Windows
# named pipes under Wine) end to end, with real sockets and threads but no
# hypervisor: tests/test_control_net.c plays the guest,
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

# A serial client: read the 200 KB pattern slowly (the UART must hold the
# guest back), check every byte, say "bye". serial_client ADDRESS [TOKEN]
serial_client() {
    python3 - "$@" <<'PY'
import sys, time
sys.path.insert(0, "tools")
from vslop_ctl import connect
s = connect(sys.argv[1], 30)
if len(sys.argv) > 2:
    s.sendall(sys.argv[2].encode() + b"\n")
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
}

free_ports() {
    python3 -c 'import socket
s = [socket.socket() for _ in range(3)]
for x in s: x.bind(("127.0.0.1", 0))
print(" ".join(str(x.getsockname()[1]) for x in s))'
}

# start_guest NAME COMMAND...: the guest side in the background, wait for "ready"
start_guest() {
    NAME=$1; shift
    LOG=$B/net-$NAME.log
    "$@" >$LOG 2>&1 &
    PID=$!
    trap 'kill $PID 2>/dev/null || true' EXIT
    for i in $(seq 300); do grep -q ready $LOG && break; sleep 0.1; done
}
fail() { echo "FAIL: control port over TCP/pipes ($NAME): $*"; cat $LOG; exit 1; }
finish_guest() {
    wait $PID || fail "the guest side did not finish"
    trap - EXIT
    RESULT="$RESULT; $NAME: $(grep "serial: sent" $LOG | tr -d '\r')"
}

# run_net NAME COMMAND...: the guest side is COMMAND CTLPORT SERIALPORT TOKEN SECONDS
run_net() {
    NAME=$1; shift
    PORTS=$(free_ports)
    P1=$(echo $PORTS | cut -d' ' -f1); P2=$(echo $PORTS | cut -d' ' -f2)
    TOKEN=net-test-$$-token
    start_guest $NAME "$@" $P1 $P2 $TOKEN 90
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
    serial_client 127.0.0.1:$P2 || fail "serial"
    finish_guest
}

# The local listeners on Linux: -control pipe:NAME (no token: the socket is
# this user's) beside a TCP port, one session at a time over both, and
# -serial tcp:PORT,token=T; then a pipe with a token and COM1 on a pipe.
run_pipes_linux() {
    NAME=linux-pipes
    XDG_RUNTIME_DIR=$(pwd)/$B/xdg; export XDG_RUNTIME_DIR
    rm -rf $B/xdg; mkdir -m 700 $B/xdg
    PORTS=$(free_ports)
    P1=$(echo $PORTS | cut -d' ' -f1); P2=$(echo $PORTS | cut -d' ' -f2); P3=$(echo $PORTS | cut -d' ' -f3)
    TOKEN=net-test-$$-token; STOK=serial-$$-token
    start_guest $NAME $B/test_control_net pipe:ctl$$ tcp:$P2,token=$STOK $TOKEN 90 127.0.0.1:$P1,token=$TOKEN
    grep -q "listening on unix $XDG_RUNTIME_DIR/vslop-ctl$$ (this user only)" $LOG || fail "where the pipe is"
    grep -q "token $TOKEN" $LOG && fail "printed a token it was given"
    [ "$(stat -c %a $B/xdg/vslop-ctl$$)" = 600 ] || fail "socket mode $(stat -c %a $B/xdg/vslop-ctl$$)"
    # a session ends on the server's side a moment after the client closes
    # it, so a client started at once can be told "busy": try again
    ctlr() { for _ in 1 2 3 4 5 6 7 8 9 10; do
        out=$(python3 tools/vslop_ctl.py "$@" 2>&1) && { printf '%s\n' "$out"; return 0; }
        case $out in *busy*) sleep 0.3;; *) printf '%s\n' "$out"; return 1;; esac
    done; printf '%s\n' "$out"; return 1; }
    C="ctlr pipe:ctl$$ none"
    $C text | grep -q "^NET TEST" || fail "pipe: text"
    $C regs | grep -q "^rip 0000000000001234" || fail "pipe: regs"
    ctlr unix:$B/xdg/vslop-ctl$$ none stat | grep -q "paused 0" || fail "unix:PATH"
    # one session at a time: TCP is refused while the pipe's is open, and back after
    python3 - ctl$$ 127.0.0.1:$P1 $TOKEN <<'PY' || fail "one session at a time"
import sys
sys.path.insert(0, "tools")
from vslop_ctl import Ctl, CtlError
a = Ctl("pipe:" + sys.argv[1], "none")
try:
    Ctl(sys.argv[2], sys.argv[3])
    raise SystemExit("a second session was let in")
except CtlError as e:
    assert "busy" in str(e), e
a.close()
import time
for i in range(30):   # the pipe's session ends on the server's side a moment later
    try:
        b = Ctl(sys.argv[2], sys.argv[3]); break
    except CtlError as e:
        if "busy" not in str(e) or i == 29: raise
        time.sleep(0.1)
assert b.cmd("help")[0] == "DATA"
b.close()
PY
    # a second vslop with the same pipe name is refused
    set +e
    $B/test_control_net pipe:ctl$$ tcp:$P3 x 1 >$B/second.log 2>&1
    R=$?
    set -e
    [ $R != 0 ] && grep -q "in use by another process" $B/second.log || { cat $B/second.log; fail "second listener on the same name"; }
    # the serial token: a wrong one is cut off with nothing sent, the right one works
    python3 - 127.0.0.1:$P2 <<'PY' || fail "serial: wrong token"
import sys, socket
sys.path.insert(0, "tools")
from vslop_ctl import connect
s = connect(sys.argv[1], 15)
s.sendall(b"not-the-token\n")
assert s.recv(100) == b"", "data after a wrong token"
PY
    serial_client 127.0.0.1:$P2 $STOK || fail "serial with a token"
    finish_guest
    unset XDG_RUNTIME_DIR

    # a pipe by path with a token, COM1 on a pipe
    NAME=linux-pipe-token
    start_guest $NAME $B/test_control_net pipe:$B/ctl.sock,token=$TOKEN pipe:$B/com1.sock $TOKEN 90
    python3 tools/vslop_ctl.py unix:$B/ctl.sock $TOKEN text | grep -q "^NET TEST" || fail "pipe with a token"
    set +e
    python3 tools/vslop_ctl.py unix:$B/ctl.sock none text >/dev/null 2>&1
    [ $? = 2 ] || fail "a pipe with a token let a client in without it"
    set -e
    serial_client unix:$B/com1.sock || fail "serial on a pipe"
    finish_guest
    [ ! -e $B/ctl.sock ] || fail "socket file left behind at exit"
}

# The same under Wine, with Windows' named pipes and tests/test_pipe_client.c
run_pipes_wine() {
    NAME=wine-pipes
    PORTS=$(free_ports)
    P1=$(echo $PORTS | cut -d' ' -f1); P3=$(echo $PORTS | cut -d' ' -f3)
    TOKEN=net-test-$$-token
    PC="wine $B/test_pipe_client.exe"
    start_guest $NAME wine $B/test_control_net.exe pipe:ctl$$ pipe:com$$ $TOKEN 90 127.0.0.1:$P1,token=$TOKEN
    grep -q 'listening on \\\\.\\pipe\\vslop-ctl'$$ $LOG || fail "where the pipe is"
    $PC ctl ctl$$ none text regs >$B/wine-pipe.txt || { cat $B/wine-pipe.txt; fail "pipe: text, regs"; }
    [ "$(grep -c "^DATA [0-9]* text" $B/wine-pipe.txt)" = 2 ] || { cat $B/wine-pipe.txt; fail "pipe replies"; }
    python3 tools/vslop_ctl.py 127.0.0.1:$P1 $TOKEN text | grep -q "^NET TEST" || fail "TCP beside the pipe"
    set +e
    wine $B/test_control_net.exe pipe:ctl$$ tcp:$P3 x 1 >$B/second.log 2>&1
    R=$?
    set -e
    [ $R != 0 ] && grep -q "cannot make" $B/second.log || { cat $B/second.log; fail "second pipe with the same name"; }
    $PC serial com$$ 200000 || fail "serial on a pipe"
    finish_guest
}

RESULT=""
run_net linux $B/test_control_net
run_pipes_linux
if [ "$CONTROL_WINE" = 1 ]; then
    command -v wine >/dev/null || { echo "FAIL: CONTROL_WINE=1 but no wine"; exit 1; }
    x86_64-w64-mingw32-gcc $CF -Isrc -o $B/test_control_net.exe tests/test_control_net.c $MACHINE_SRCS $CTL_SRCS $HOST_WIN -lws2_32 -lbcrypt
    x86_64-w64-mingw32-gcc $CF -o $B/test_pipe_client.exe tests/test_pipe_client.c
    WINEDEBUG=-all; export WINEDEBUG
    run_net windows-wine wine $B/test_control_net.exe
    run_pipes_wine
fi
echo "PASS: control port and COM1 over real TCP sockets and local pipes${RESULT}"
