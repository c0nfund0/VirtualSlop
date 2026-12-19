#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/bios/* src/dev/dev_ata.*
# Boots Alpine Linux's installer ISO the way a user would - the built-in BIOS,
# El Torito, ISOLINUX - to a login, logs in and runs commands that show the
# CD (IDE/ATAPI), PCI and interrupts in use. Exercises nearly the whole
# machine. Needs a usable /dev/kvm; downloads the ISO (about 64 MB) into
# build/ once.
#
# Driven over COM1 (-serial tcp:, tools/vslop_serial.py): Alpine has a getty
# there. Not the screen: since the std-VGA device (8c3ffdd) Alpine's
# bochs DRM driver turns the console into a framebuffer, whose text vslop
# cannot read, and the serial login came before the screen's, so keys typed
# at it were lost (CI failed from 445410a until 2026-12-17). The keyboard
# still gets its check: a line typed on the screen's console (control port
# "keys") must come out on the serial line.
#
# Not part of `make test`: on a development machine that is itself a VM,
# nested KVM can corrupt the guest kernel while it loads modules (see
# docs/QUESTIONS.md), which this boot does many times. CI runs it.
set -e
cd "$(dirname "$0")/.."
URL=https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/alpine-virt-3.20.8-x86_64.iso
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}

[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: ISO boot test (no usable /dev/kvm)"; exit 0; }
make -s build/vslop
if [ ! -s "$ISO" ]; then
    curl -sSfL -m 600 -o "$ISO.part" "$URL" && mv "$ISO.part" "$ISO" ||
        { rm -f "$ISO.part"; echo "SKIP: ISO boot test (could not download the ISO)"; exit 0; }
fi

LOG=build/test-iso-boot.log
SLOG=build/test-iso-boot-serial.log
set -- $(python3 -c 'import socket
s=[socket.socket() for _ in range(2)]
[x.bind(("127.0.0.1",0)) for x in s]
print(*[x.getsockname()[1] for x in s])')
SP=$1 CP=$2 TOK=isotest-$$-token
rm -f "$SLOG"
build/vslop -cdrom "$ISO" -boot d -m 512 -kbd us -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK \
    </dev/null >"$LOG" 2>&1 &
VP=$!
# wait until vslop listens (a probe this early takes no output away)
python3 -c 'import socket, sys, time
for _ in range(100):
    try: socket.create_connection(("127.0.0.1", int(sys.argv[1])), 1).close(); break
    except OSError: time.sleep(0.1)' $SP
ok=0
if python3 tools/vslop_serial.py 127.0.0.1:$SP linux-login 'send:root\r' linux-shell \
       'send:grep -c -E "ata_piix|IO-APIC" /proc/interrupts; ls /sys/bus/pci/devices; mount | grep -c iso9660; echo vslop-$((6*7))\r' \
       expect:vslop-42 --timeout 120 --log "$SLOG" 2>>"$LOG"; then
    # the keyboard: log in on the screen's console and write to the serial line
    for i in 1 2 3 4 5 6 7 8 9 10; do
        python3 tools/vslop_ctl.py 127.0.0.1:$CP $TOK keys 'root\recho kbd-$((6*7)) >/dev/ttyS0\r' >/dev/null 2>&1 || true
        if python3 tools/vslop_serial.py 127.0.0.1:$SP expect:kbd-42 --timeout 6 --quiet 2>/dev/null; then ok=1; break; fi
    done
fi
python3 tools/vslop_ctl.py 127.0.0.1:$CP $TOK poweroff >/dev/null 2>&1 || kill $VP 2>/dev/null || true
wait $VP 2>/dev/null || true
if [ $ok = 1 ]; then
    echo "PASS: Alpine ISO boots through the BIOS to a login and a shell; the keyboard types on its console"
else
    tail -30 "$LOG"; echo "---- serial ----"; tail -c 2000 "$SLOG" 2>/dev/null
    echo "FAIL: ISO boot test (logs: $LOG, $SLOG)"
    exit 1
fi
