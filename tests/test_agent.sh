#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The guest agent's host side without a hypervisor (tests/test_agent.c):
# the protocol (src/ctl/agent_proto.c), the virtio-serial device
# (src/dev/dev_virtio_serial.c) driven like Linux's virtio_console, and the
# host agent (src/ctl/agent.c) end to end with a real folder. ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/agent-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_agent tests/test_agent.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_agent >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: guest agent unit test"; exit 1; }
echo "PASS: guest agent: $(tail -n 1 $B/log)"
