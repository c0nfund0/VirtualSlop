#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/agent* src/dev/dev_virtio_serial.* src/dev/dev_virtio.* tools/guest-agent/*
# The guest agent with a real Linux guest on KVM: Alpine's kernel (its
# virtio_console is built in) and an initrd with BusyBox and the Linux
# agent (build/vslop-agent, static). tests/test_agent_linux.py drives it
# over COM1 (-serial tcp:) and the control port: clipboard both ways (the
# agent's file backend), a file from the host (`drop`) and one from the
# guest (`vslop-agent send`), MD5s compared on both sides, a guest file
# with a hostile name, and a snapshot refused mid-transfer.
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
python3 tests/make_initrd.py $W/initrd.gz "$BB" bin/vslop-agent=build/vslop-agent >/dev/null
head -c 1500000 /dev/urandom > $W/xfer/hostfile.bin
. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=agenttest0123456789abcdef
LOG=$W/vslop.log
build/vslop -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz -m 256 -append "console=ttyS0" -agent -agent-dir $W/xfer \
    -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK -snapdir $W </dev/null >$LOG 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
python3 tests/test_agent_linux.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK $W >$W/test.log 2>&1 && R=0 || R=1
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
if [ $R = 0 ]; then
    tail -n 1 $W/test.log
else
    cat $W/test.log; echo "--- vslop:"; tail -n 30 $LOG
    echo "FAIL: agent Linux test (logs in $W)"
fi
exit $R
