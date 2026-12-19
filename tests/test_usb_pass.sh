#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/usb_pass.* src/net/usbip.* src/dev/dev_xhci.* src/dev/usb_hid.h tests/usbip_fake.py
# Host USB devices over USB/IP (docs/USB_PASSTHROUGH.md) without hardware
# or a hypervisor: tests/test_usb_pass.c drives the xHCI like a driver, on
# the stub machine with real sockets and threads, against
# tests/usbip_fake.py (mass storage at high speed and SuperSpeed, a
# loopback device), then against one fake server per fault (oversized
# reply, unknown seqnum, connection lost mid-transfer, garbage, wrong
# version, closed after a URB, IN data dribbled while the transfer is
# cancelled and then answered twice, a slow import), and the reply races
# of AUD-01/AUD-17 step by step ("race"), with isochronous replies and
# their races. Under ASan and UBSan, then TSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
. tests/free_port.sh
B=build/usbpass
mkdir -p $B
CF="-std=gnu11 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc"
SRCS="tests/test_usb_pass.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX -lm"
cc $CF -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -o $B/test_usb_pass $SRCS
PIDS=""
cleanup() { for p in $PIDS; do kill $p 2>/dev/null || true; done; }
trap cleanup EXIT INT TERM
start() {   # start PORT [fake options]: a server, waits until it listens
    port=$1; shift
    rm -f $B/ready-$port
    python3 tests/usbip_fake.py $port --ready $B/ready-$port "$@" 2>>$B/fake.err &
    PIDS="$PIDS $!"
    for i in $(seq 100); do [ -f $B/ready-$port ] && return 0; sleep 0.05; done
    echo "FAIL: the fake USB/IP server did not start"; exit 1
}
run() {   # run LABEL BINARY
    rm -f $B/fake.log
    P=$(free_port); start $P --log $B/fake.log
    ARGS=""
    if ! $2 race >$B/race-$1.txt 2>&1; then
        cat $B/race-$1.txt; echo "FAIL: USB/IP reply races ($1)"; exit 1
    fi
    tail -1 $B/race-$1.txt
    for f in bigreply badseq dropmid garbage badversion dribble slowimport; do
        Q=$(free_port); start $Q --fault $f; ARGS="$ARGS $f:$Q"
    done
    Q=$(free_port); start $Q --close-after 1; ARGS="$ARGS close:$Q"
    if ! $2 $P $B/fake.log $ARGS >$B/out-$1.txt 2>&1; then
        cat $B/out-$1.txt; echo "FAIL: USB/IP passthrough ($1; log $B/out-$1.txt, server log $B/fake.log)"; exit 1
    fi
    cleanup; PIDS=""
    tail -1 $B/out-$1.txt
}
run asan $B/test_usb_pass
# TSan fails at start on kernels with many ASLR bits; without ASLR (setarch -R) it runs
NOASLR=""
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null; then
    TSAN_OPTIONS=report_bugs=0 $B/probe 2>/dev/null || { setarch -R true 2>/dev/null && TSAN_OPTIONS=report_bugs=0 setarch -R $B/probe 2>/dev/null && NOASLR="setarch -R"; }
fi
if [ -n "$NOASLR" ] || { [ -x $B/probe ] && TSAN_OPTIONS=report_bugs=0 $B/probe 2>/dev/null; }; then
    cc $CF -O1 -fsanitize=thread -o $B/test_usb_pass_tsan $SRCS
    TSAN_OPTIONS="halt_on_error=1" run tsan "$NOASLR $B/test_usb_pass_tsan"
else
    echo "SKIP: USB/IP passthrough under TSan (no working -fsanitize=thread)"
fi
