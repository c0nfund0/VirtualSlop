#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop-gpup-boot.sh - run at boot by vslop-gpup.service (docs/GPUP_PLAN.md
# 6.2). Only in a Hyper-V (HCS) VM: under vslop's own engine it does
# nothing. Fetches the host's --in folder over HvSocket (a newer
# vslop-gpup-test.sh there replaces the installed one, so the tests change
# without another prep), runs the tests with their output going to the
# host's run log ("hv|" lines) and to /var/log/vslop-gpup.log, and sends
# the log to the host's --out folder as text-NNNN-linux-report.txt.
D=/usr/local/lib/vslop-gpup
IN=/var/lib/vslop-gpup/in
LOG=/var/log/vslop-gpup.log
[ "$(systemd-detect-virt 2>/dev/null)" = microsoft ] || exit 0
[ -d /sys/bus/vmbus/devices ] || exit 0
modprobe hv_sock 2>/dev/null
rm -rf "$IN"
python3 -I "$D/vslop-hv.py" fetch "$IN" > /run/vslop-gpup-fetch.txt 2>&1
T="$D/vslop-gpup-test.sh"
[ -s "$IN/vslop-gpup-test.sh" ] && T="$IN/vslop-gpup-test.sh"
{
    echo "vslop-gpup: $(date -Is) test script $T"
    cat /run/vslop-gpup-fetch.txt
    sh "$T" 2>&1
    echo "vslop-gpup: done $(date -Is)"
} | python3 -I "$D/vslop-hv.py" log > "$LOG" 2>&1
python3 -I "$D/vslop-hv.py" send linux-report "$LOG"
exit 0
