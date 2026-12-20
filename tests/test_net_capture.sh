#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_pcap.* src/host/host_posix.c tests/pcap_check.py
# Packet capture (-net user,capture=FILE: src/net/net_pcap.c) without a
# hypervisor:
# tests/test_net_capture.c with real files in a scratch folder, the real
# writer thread; the capture file read back by tests/pcap_check.py too.
# With ASan and UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/net-capture-test
rm -rf $B; mkdir -p $B/files
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -o $B/test_net_capture tests/test_net_capture.c $MACHINE_SRCS $HOST_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 timeout 120 $RUN $B/test_net_capture $PWD/$B/files >$B/log 2>&1 || { cat $B/log; echo "FAIL: packet capture"; exit 1; }
# capture-max: one log line, however many frames came after
n=$(grep -c 'reached its 1 MB (capture-max); capture stopped' $B/log || true)
[ "$n" = 1 ] || { cat $B/log; echo "FAIL: capture-max logged $n times (want once)"; exit 1; }
n=$(grep -c 'writing .*werr.pcap failed; capture stopped' $B/log || true)
[ "$n" = 1 ] || { cat $B/log; echo "FAIL: the write error logged $n times (want once)"; exit 1; }
R=$(python3 -I tests/pcap_check.py $B/files/full.pcap --min-frames 100) || { echo "$R"; echo "FAIL: pcap_check.py on the capture"; exit 1; }
# pcap_check.py itself: a cut file and a wrong header are refused
head -c 1000 $B/files/full.pcap > $B/cut.pcap
! python3 -I tests/pcap_check.py $B/cut.pcap >/dev/null || { echo "FAIL: pcap_check.py took a cut file"; exit 1; }
printf 'xxxx' | dd of=$B/cut.pcap conv=notrunc 2>/dev/null
! python3 -I tests/pcap_check.py $B/cut.pcap >/dev/null || { echo "FAIL: pcap_check.py took a wrong header"; exit 1; }
echo "PASS: packet capture: $(tail -n 1 $B/log); pcap_check.py: $R"
