#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/serial_tcp.* src/dev/uart.*
# tools/vslop_serial.py (waiting on a guest's serial console) against fake
# serial lines and a fake manager: SAC-style escape sequences, timeouts, an
# early close, --failon, the Windows shutdown sequence, --fresh, mgr:NAME
# and vslop_mgrctl.py's "serial". No hypervisor.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
python3 -X dev tests/test_serial_wait.py >build/serial-wait-test.out 2>&1 || { cat build/serial-wait-test.out; echo "FAIL: vslop_serial.py"; exit 1; }
echo "PASS: vslop_serial.py: $(tail -n 1 build/serial-wait-test.out)"

# With /dev/kvm and the Linux test kernel (tests/test_linux_boot.sh fetches
# it): a real vslop, its -serial tcp: line, boot to the shell, a command,
# poweroff seen as the line closing. -control holds the KVM build running
# (batch mode would stop once the screen is quiet).
K=${VSLOP_TEST_KERNEL:-build/test-vmlinuz}
if [ -r /dev/kvm ] && [ -w /dev/kvm ] && [ -s "$K" ] && [ -s build/test-initrd.gz ]; then
    make -s build/vslop
    set -- $(python3 -c 'import socket
s=[socket.socket() for _ in range(2)]
[x.bind(("127.0.0.1",0)) for x in s]
print(*[x.getsockname()[1] for x in s])')
    build/vslop -kernel "$K" -initrd build/test-initrd.gz -serial tcp:127.0.0.1:$1 -control 127.0.0.1:$2 \
        </dev/null >build/serial-wait-kvm.log 2>&1 &
    VP=$!
    sleep 0.3
    if python3 tools/vslop_serial.py 127.0.0.1:$1 linux-shell 'send:echo sw-$((6*7))\r' expect:sw-42 \
           'send:poweroff -f\r' eof --timeout 60 --log build/serial-wait-kvm-serial.log 2>>build/serial-wait-kvm.log &&
       wait $VP && grep -q 'guest powered off' build/serial-wait-kvm.log; then
        echo "PASS: vslop_serial.py waits for a real Linux guest on KVM (shell, command, poweroff)"
    else
        kill $VP 2>/dev/null || true
        tail -20 build/serial-wait-kvm.log; echo "FAIL: vslop_serial.py with a real guest on KVM"; exit 1
    fi
else
    echo "SKIP: vslop_serial.py with a real guest (needs /dev/kvm, $K and build/test-initrd.gz)"
fi
