#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/agent* src/dev/dev_virtio_serial.* src/dev/dev_virtio.* tools/guest-agent/*
# The guest agent with a real Linux guest on KVM: Alpine's kernel (its
# virtio_console is built in) and an initrd with BusyBox and the Linux
# agent (build/vslop-agent, static). tests/test_agent_linux.py drives it
# over COM1 (-serial tcp:) and the control port: clipboard both ways (the
# agent's file backend), a file from the host (`drop`) and one from the
# guest (`vslop-agent send`), MD5s compared on both sides, a guest file
# with a hostile name, and a snapshot refused mid-transfer. Protocol 2:
# `agent ip` (addresses put on lo: the initrd has no network driver),
# `agent time-sync` and the clock set by itself after a snapshot load, and
# `shutdown` done by the agent (a stand-in systemctl that runs poweroff -f;
# the guest has nothing that answers the power button). Protocol 3: the
# `drop` announced to the agent as a batch and ended, and a guest file
# named evil.url landing as evil.url_ (file transfer is on here with
# -agent-files both; it is off by default).
#
# Needs /dev/kvm, a static busybox, bsdtar, python3 and Alpine's ISO
# (build/test-alpine.iso, as tests/test_iso_boot.sh downloads it). Skips
# (exit 0) without them.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: agent Linux test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: agent Linux test (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null || { echo "SKIP: agent Linux test (needs bsdtar)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: agent Linux test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
make -s build/vslop build/vslop-agent
W=build/agent-linux
rm -rf $W; mkdir -p $W/iso $W/xfer
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt
printf '%s\n' '#!/bin/sh' 'echo "fake systemctl: $*" >/dev/console' \
    'case "$*" in *poweroff*) exec poweroff -f ;; *reboot*) exec reboot -f ;; esac' 'exit 1' > $W/systemctl
chmod +x $W/systemctl
python3 tests/make_initrd.py $W/initrd.gz "$BB" bin/vslop-agent=build/vslop-agent bin/systemctl=$W/systemctl >/dev/null
head -c 1500000 /dev/urandom > $W/xfer/hostfile.bin
. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=agenttest0123456789abcdef
LOG=$W/vslop.log
build/vslop -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz -m 512 -append "console=ttyS0" -agent -agent-files both -agent-dir $W/xfer \
    -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK -snapdir $W </dev/null >$LOG 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
python3 tests/test_agent_linux.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK $W >$W/test.log 2>&1 && R=0 || R=1
if [ $R = 0 ]; then   # the test ends with a shutdown through the agent: vslop exits by itself
    for _ in $(seq 1 100); do kill -0 $VP 2>/dev/null || break; sleep 0.2; done
    if kill -0 $VP 2>/dev/null; then echo "FAIL: vslop still running 20 s after the agent's shutdown" >>$W/test.log; R=1
    elif grep -q "pressing its power button" $LOG; then echo "FAIL: the power button was pressed: the agent did not shut down" >>$W/test.log; R=1
    fi
fi
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
if [ $R = 0 ]; then
    tail -n 1 $W/test.log
else
    cat $W/test.log; echo "--- vslop:"; tail -n 30 $LOG
    echo "FAIL: agent Linux test (logs in $W)"
fi
exit $R
