#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/vnc.c src/ctl/vnc.h
# -vnc on a real guest (KVM): tests/bootdemo.img under vslop with -vnc and
# -control; tests/test_vnc_linux.py connects as a viewer, compares the
# picture with the control port's "screen" (raw and hextile), types keys
# (keysyms and QEMU scan codes) the boot sector echoes, checks an
# incremental update; again with a password; and -vnc's refusals (another
# address without a password, a bad password file, -profile secure).
set -e
cd "$(dirname "$0")/.."
TIDY="build/vnc-linux"; . tests/tidy.sh
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: VNC guest test: no /dev/kvm"; exit 0; }
make -s build/vslop
B=build/vnc-linux
mkdir -p $B
PID=""
cleanup() { [ -n "$PID" ] && kill "$PID" 2>/dev/null; wait 2>/dev/null; true; }
trap cleanup EXIT INT TERM
free_port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }

run() {   # PASSWORD (or empty)
    VP=$(free_port); CP=$(free_port)
    PW=""; [ -n "$1" ] && { printf '%s\n' "$1" >$B/pw; PW=",password=$B/pw"; }
    build/vslop -fda tests/bootdemo.img -vnc "$VP$PW" -control "$CP,token=vnctest-token" </dev/null >$B/out 2>$B/err &
    PID=$!
    i=0; until grep -q "vnc: listening" $B/err 2>/dev/null && grep -q "control: listening" $B/err; do
        i=$((i + 1)); [ $i -gt 100 ] && { cat $B/err; echo "FAIL: vslop did not start"; exit 1; }; sleep 0.1; done
    python3 tests/test_vnc_linux.py "$VP" "$CP" vnctest-token $1 || { cat $B/err; exit 1; }
    kill "$PID"; wait "$PID" 2>/dev/null || true; PID=""
}
run ""
run "s3cr3t"

# refusals
if build/vslop -fda tests/bootdemo.img -vnc 0.0.0.0:5999 -batch 2>$B/err; then echo "FAIL: 0.0.0.0 without a password accepted"; exit 1; fi
grep -q "needs ,password=FILE" $B/err || { cat $B/err; echo "FAIL: no reason given"; exit 1; }
: >$B/empty
if build/vslop -fda tests/bootdemo.img -vnc "$(free_port),password=$B/empty" -batch 2>$B/err; then echo "FAIL: empty password accepted"; exit 1; fi
grep -q "is empty" $B/err || { cat $B/err; echo "FAIL: empty password reason"; exit 1; }
echo 123456789 >$B/long
if build/vslop -fda tests/bootdemo.img -vnc "$(free_port),password=$B/long" -batch 2>$B/err; then echo "FAIL: 9-character password accepted"; exit 1; fi
if build/vslop -profile secure -vnc 0.0.0.0:5999,password=$B/pw -batch 2>$B/err; then echo "FAIL: -profile secure let -vnc listen widely"; exit 1; fi
grep -q "\-vnc" $B/err || { cat $B/err; echo "FAIL: profile reason"; exit 1; }
echo "PASS: VNC on a real guest: picture = screen (raw, hextile), keys reach the guest, password, refusals"
