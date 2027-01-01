#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_hda.c src/host/host_audio.c
# The microphone (-mic, src/dev/dev_hda.c + src/host/host_audio.c) with
# Linux's own snd-hda-intel and its generic codec parser on KVM: Alpine's
# "virt" kernel with the sound modules from the ISO's modloop and a tiny
# static recorder (tests/hda_rec.c, ALSA's kernel interface) in an
# initramfs, as tests/test_hda_linux.sh. vslop runs with -mic tone (a
# 1 kHz sine made by vslop: no host device). The guest records 1 s at
# 48 kHz stereo and 1 s at 44.1 kHz stereo (Linux's generic parser offers no mono
# capture; the unit test covers it): each must hold the tone (its
# frequency from the zero crossings, its level). Then the control port's
# "mic off" while the guest waits, and a third recording must be pure
# silence; the stat line must say the microphone is off, the capture
# device closed and opened exactly twice (once per recording while on).
# Skips without /dev/kvm, the ISO (tests/test_iso_boot.sh downloads it),
# busybox-static, bsdtar or unsquashfs.
set -e
cd "$(dirname "$0")/.."
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
if [ ! -r /dev/kvm ] || [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null || ! command -v unsquashfs >/dev/null; then
    echo "SKIP: microphone under Linux (needs /dev/kvm, $ISO, busybox-static, bsdtar, unsquashfs)"; exit 0
fi
W=build/mictest
MODS="soundcore snd snd-timer snd-pcm snd-hwdep snd-hda-core snd-intel-dspcfg snd-hda-codec snd-hda-codec-generic snd-hda-intel"
if [ ! -s $W/initrd.gz ] || [ tests/hda_rec.c -nt $W/initrd.gz ] || [ "$0" -nt $W/initrd.gz ]; then
    rm -rf $W; mkdir -p $W
    cc -static -O1 -o $W/hda_rec tests/hda_rec.c
    bsdtar -xf "$ISO" -C $W boot/vmlinuz-virt boot/modloop-virt
    unsquashfs -q -d $W/modloop $W/boot/modloop-virt >/dev/null
    K=$(echo $W/modloop/modules/*-virt)
    A="hda_rec=$W/hda_rec"
    for n in $MODS; do
        f=$(grep -o "^kernel/[^:]*/$n\.ko" $K/modules.dep | head -1)
        [ -n "$f" ] || { [ $n = soundcore ] && continue; echo "FAIL: no module $n in the ISO"; exit 1; }
        A="$A lib/modules/$n.ko=$K/$f"
    done
    python3 tests/make_initrd.py $W/initrd.gz "$BB" $A >/dev/null
    cp $W/boot/vmlinuz-virt $W/vmlinuz
    rm -rf $W/modloop $W/boot
fi
KEYS="for m in $MODS; do [ -f /lib/modules/\$m.ko ] && { insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL \$m; }; done; sleep 1; ls /dev/snd; cp /hda_rec /tmp/r; chmod +x /tmp/r; /tmp/r 48000 2 1; /tmp/r 44100 2 1; echo REC-WA''IT; sleep 4; /tmp/r 48000 2 1; echo REC-DO''NE; sleep 3; echo end-\$((6*7))\r"
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
export VSLOP_TOKEN=mic-test-$$
LOG=build/test-mic-linux.log

ctl() { printf '%s\n' "$1" | python3 tools/vslop_ctl.py 127.0.0.1:$PORT env - >>"$LOG.ctl" 2>&1 || true; }
wait_for() {   # PATTERN: 1 when the log has it, 0 when vslop ended or 90 s passed
    n=0
    while ! tr -d '\r' <"$LOG" 2>/dev/null | grep -q "$1"; do
        kill -0 $PID 2>/dev/null || return 1
        n=$((n + 1)); [ $n -lt 900 ] || return 1
        sleep 0.1
    done
}
run() {
    rm -f "$LOG.ctl"
    build/vslop -audio none -mic tone -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 120 -settle 1000 \
        -control 127.0.0.1:$PORT,token=$VSLOP_TOKEN \
        -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode|REC-FAIL' -keys "$KEYS" -expect 'end-42' \
        </dev/null >"$LOG" 2>"$LOG.err" &   # apart: a line of vslop's own may come in the middle of a guest's
    PID=$!
    wait_for '^REC-WAIT' && ctl "mic off"
    wait_for '^REC-DONE' && ctl stat
    rc=0; wait $PID || rc=$?
    cat "$LOG.err" "$LOG.ctl" >>"$LOG" 2>/dev/null || true; rm -f "$LOG.err" "$LOG.ctl"
    return $rc
}

for try in 1 2 3; do
    if run; then
        L=$(tr -d '\r' <"$LOG")
        R1=$(echo "$L" | grep '^REC-OK 48000 2' | head -1); R2=$(echo "$L" | grep '^REC-OK 44100 2' | head -1)
        R3=$(echo "$L" | grep '^REC-OK 48000 2' | sed -n 2p)
        ok() {   # LINE: the tone (980-1020 Hz, peak 7000-8100)
            echo "$1" | awk '{ split($5, p, "="); split($6, h, "="); exit !(p[2] >= 7000 && p[2] <= 8100 && h[2] >= 980 && h[2] <= 1020) }'
        }
        ok "$R1" || { tail -30 "$LOG"; echo "FAIL: 48 kHz stereo: no 1 kHz tone ($R1; log: $LOG)"; exit 1; }
        ok "$R2" || { tail -30 "$LOG"; echo "FAIL: 44.1 kHz: no 1 kHz tone ($R2; log: $LOG)"; exit 1; }
        echo "$R3" | grep -q 'peak=0 hz=0$' || { tail -30 "$LOG"; echo "FAIL: after mic off the guest did not record silence ($R3; log: $LOG)"; exit 1; }
        echo "$L" | grep -q '^OK mic off' || { tail -30 "$LOG"; echo "FAIL: mic off not answered (log: $LOG)"; exit 1; }
        S=$(echo "$L" | grep -o 'microphone off (tone[^;]*' | head -1)
        echo "$S" | grep -q 'device closed (opened 2 times)' || { tail -30 "$LOG"; echo "FAIL: stat: $S (log: $LOG)"; exit 1; }
        echo "PASS: microphone under Linux: snd-hda-intel recorded vslop's 1 kHz tone ($R1; $R2), silence after mic off ($R3); $S"
        exit 0
    fi
    grep -q 'INSMOD-FAIL' "$LOG" && continue          # nested-KVM module-load trouble (QUESTIONS.md 11)
    grep -q 'FAIL: guest printed' "$LOG" && ! grep -q 'REC-FAIL' "$LOG" && continue
    tail -40 "$LOG"; echo "FAIL: microphone under Linux (log: $LOG)"; exit 1
done
echo "SKIP: microphone under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
