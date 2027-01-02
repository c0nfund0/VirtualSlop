#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The guest agent's host side without a hypervisor (tests/test_agent.c):
# the protocol (src/ctl/agent_proto.c), the virtio-serial device
# (src/dev/dev_virtio_serial.c) driven like Linux's virtio_console, and the
# host agent (src/ctl/agent.c) end to end with a real folder; its stream
# transport (src/ctl/agent_stream.c) and the guest agent's vsock path
# (tests/test_agent_stream.c). ASan + UBSan.
# covers: src/ctl/agent.c src/ctl/agent_proto.c src/ctl/agent_stream.c tools/guest-agent/vslop-agent.c tools/guest-agent/clip_x11.h
set -e
cd "$(dirname "$0")/.."
unset DISPLAY WAYLAND_DISPLAY   # the agent under test opens received folders on a desktop: not on the developer's
. tests/srcs.sh
B=build/agent-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
# AGENT_RUN_FILES: the per-run cap on files from the guest, small enough
# to reach in a test (agent.c's knob; the cap is the same code at 10000)
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -DAGENT_RUN_FILES=400u -Isrc -o $B/test_agent tests/test_agent.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_agent >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: guest agent unit test"; exit 1; }
echo "PASS: guest agent: $(tail -n 1 $B/log)"
# Trees of files and the list of VMs (XFER_*, TARGETS): the codec, path and
# name cleaning, the receiver's account. Pure code.
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/test_agent_xfer tests/test_agent_xfer.c src/ctl/agent_proto.c
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_agent_xfer >$B/log-xfer 2>&1 ||
    { cat $B/log-xfer; echo "FAIL: trees of files: the protocol"; exit 1; }
echo "PASS: trees of files: $(tail -n 1 $B/log-xfer)"
# The second transport (src/ctl/agent_stream.c, -engine hcs's Hyper-V
# socket): in memory and over a socket pair (threads, the real lock); then
# the Linux guest agent over vsock on this machine (skipped without it).
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_agent_stream tests/test_agent_stream.c \
    $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX -lpthread
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_agent_stream >$B/log-stream 2>&1 ||
    { cat $B/log-stream; echo "FAIL: guest agent over a stream"; exit 1; }
echo "PASS: guest agent over a stream: $(tail -n 1 $B/log-stream)"
# the same under TSan: the serving thread against the test's (the device lock)
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null; then
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=thread -Isrc -o $B/test_agent_stream_tsan \
        tests/test_agent_stream.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX -lpthread
    TRUN=""; setarch -R true 2>/dev/null && TRUN="setarch -R"
    TSAN_OPTIONS=halt_on_error=1 $TRUN $B/test_agent_stream_tsan >$B/log-stream-tsan 2>&1 ||
        { cat $B/log-stream-tsan; echo "FAIL: guest agent over a stream (TSan)"; exit 1; }
    echo "PASS: guest agent over a stream under TSan: $(tail -n 1 $B/log-stream-tsan)"
fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/vslop-agent tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_agent_stream vsock $B/vslop-agent >$B/log-vsock 2>&1 ||
    { cat $B/log-vsock; echo "FAIL: the guest agent over vsock"; exit 1; }
if grep -q '^SKIP' $B/log-vsock; then grep '^SKIP' $B/log-vsock
else echo "PASS: the guest agent over vsock: $(tail -n 1 $B/log-vsock)"; fi
