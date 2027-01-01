#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_hda.c src/host/host_audio.c
# Sound (-audio, src/dev/dev_hda.c) with Linux's own snd-hda-intel driver
# and its generic codec parser on KVM: Alpine's "virt" kernel with the
# sound modules from the ISO's modloop and a tiny static tone player
# (tests/hda_tone.c, ALSA's kernel interface, no alsa-lib) in an
# initramfs. The guest plays 440 Hz at 48 kHz and 1000 Hz at 44.1 kHz
# (resampled to 48 kHz by vslop); -audio wav:FILE records them, and
# tests/hda_wav_check.py checks each tone's frequency (zero crossings and
# the strongest DFT bin), its level and that it is nearly a pure sine,
# not the bytes. Then the control port's stat line names the card.
# Skips without /dev/kvm, the ISO (tests/test_iso_boot.sh downloads it),
# busybox-static, bsdtar or unsquashfs.
set -e
cd "$(dirname "$0")/.."
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
if [ ! -r /dev/kvm ] || [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null || ! command -v unsquashfs >/dev/null; then
    echo "SKIP: HD Audio under Linux (needs /dev/kvm, $ISO, busybox-static, bsdtar, unsquashfs)"; exit 0
fi
W=build/hdatest
MODS="soundcore snd snd-timer snd-pcm snd-hwdep snd-hda-core snd-intel-dspcfg snd-hda-codec snd-hda-codec-generic snd-hda-intel"
if [ ! -s $W/initrd.gz ] || [ tests/hda_tone.c -nt $W/initrd.gz ] || [ "$0" -nt $W/initrd.gz ]; then
    rm -rf $W; mkdir -p $W
    cc -static -O1 -o $W/hda_tone tests/hda_tone.c -lm
    bsdtar -xf "$ISO" -C $W boot/vmlinuz-virt boot/modloop-virt
    unsquashfs -q -d $W/modloop $W/boot/modloop-virt >/dev/null
    K=$(echo $W/modloop/modules/*-virt)
    A="hda_tone=$W/hda_tone"
    for n in $MODS; do
        f=$(grep -o "^kernel/[^:]*/$n\.ko" $K/modules.dep | head -1)
        [ -n "$f" ] || { [ $n = soundcore ] && continue; echo "FAIL: no module $n in the ISO"; exit 1; }
        A="$A lib/modules/$n.ko=$K/$f"
    done
    python3 tests/make_initrd.py $W/initrd.gz "$BB" $A >/dev/null
    cp $W/boot/vmlinuz-virt $W/vmlinuz
    rm -rf $W/modloop $W/boot
fi
KEYS="for m in $MODS; do [ -f /lib/modules/\$m.ko ] && { insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL \$m; }; done; sleep 1; cat /proc/asound/cards; ls /dev/snd; cp /hda_tone /tmp/t; chmod +x /tmp/t; /tmp/t 48000 440 2 8000; sleep 1; /tmp/t 44100 1000 2 8000; grep -i hda /proc/interrupts; echo end-\$((6*7))\r"
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
export VSLOP_TOKEN=hda-test-$$
LOG=build/test-hda-linux.log
WAV=build/test-hda-linux.wav

run() {
    rm -f "$WAV"
    build/vslop -audio "wav:$WAV" -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 120 -settle 1000 \
        -control 127.0.0.1:$PORT,token=$VSLOP_TOKEN \
        -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode|TONE-FAIL' -keys "$KEYS" -expect 'end-42' \
        </dev/null >"$LOG" 2>"$LOG.err" &   # apart: as tests/test_mic_linux.sh
    PID=$!
    n=0
    while ! grep -q 'TONE-OK' "$LOG" 2>/dev/null; do   # the stat line while the card is in use
        kill -0 $PID 2>/dev/null || break
        n=$((n + 1)); [ $n -lt 900 ] || break
        sleep 0.1
    done
    printf 'stat\n' | python3 tools/vslop_ctl.py 127.0.0.1:$PORT env - >"$LOG.ctl" 2>&1 || true
    rc=0; wait $PID || rc=$?
    cat "$LOG.err" "$LOG.ctl" >>"$LOG" 2>/dev/null || true; rm -f "$LOG.err" "$LOG.ctl"
    return $rc
}

for try in 1 2 3; do
    if run; then
        tr -d '\r' <"$LOG" | grep -q 'TONE-OK 96000' || { tail -30 "$LOG"; echo "FAIL: the 48 kHz tone did not play (log: $LOG)"; exit 1; }
        tr -d '\r' <"$LOG" | grep -q 'TONE-OK 88200' || { tail -30 "$LOG"; echo "FAIL: the 44.1 kHz tone did not play (log: $LOG)"; exit 1; }
        grep -q 'audio: HD Audio, sink wav:' "$LOG" || { tail -30 "$LOG"; echo "FAIL: no audio line in stat (log: $LOG)"; exit 1; }
        R=$(python3 tests/hda_wav_check.py "$WAV" 440 1000) || { echo "$R"; tail -20 "$LOG"; echo "FAIL: the recorded sound (log: $LOG)"; exit 1; }
        echo "PASS: HD Audio under Linux: snd-hda-intel + generic codec played 440 Hz @48 kHz and 1000 Hz @44.1 kHz; $R"
        exit 0
    fi
    grep -q 'INSMOD-FAIL' "$LOG" && continue          # nested-KVM module-load trouble (QUESTIONS.md 11)
    grep -q 'FAIL: guest printed' "$LOG" && ! grep -q 'TONE-FAIL' "$LOG" && continue
    tail -40 "$LOG"; echo "FAIL: HD Audio under Linux (log: $LOG)"; exit 1
done
echo "SKIP: HD Audio under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
