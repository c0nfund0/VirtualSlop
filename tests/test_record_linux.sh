#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# covers: src/host/host_record.* src/host/rec_avi.c src/host/jpeg_enc.* src/core/capture.* src/ctl/control.*
# The screen recorder with a real Linux guest on KVM, driven like the
# manager does it: the control port's "record start" while the guest
# writes a new line onto the VGA text screen every 0.2 s (through
# /dev/mem, as the kernel's console is on COM1), "record status",
# "record stop" after 5 s, a "screenshot"; then
#  - tests/avi_check.py reads the AVI (index, counts, every JPEG, the
#    picture changing), ffprobe/ffmpeg too when installed;
#  - the files are owner-only (0600) in the -capture-dir folder;
#  - the same name again is refused (never overwritten);
#  - -record FILE at start, the guest powering off while it records: the
#    file is finished at exit and plays.
# Needs /dev/kvm and build/test-vmlinuz + build/test-initrd.gz (made by
# tests/test_linux_boot.sh); skips (exit 0) without.
set -e
cd "$(dirname "$0")/.."
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: recording with a Linux guest (no usable /dev/kvm)"; exit 0; }
K=${VSLOP_TEST_KERNEL:-build/test-vmlinuz}
I=build/test-initrd.gz
[ -s "$K" ] && [ -s "$I" ] || { echo "SKIP: recording with a Linux guest (run tests/test_linux_boot.sh first for $K and $I)"; exit 0; }
make -s build/vslop
W=build/record-linux
rm -rf $W; mkdir -p $W/caps
. tests/free_port.sh; PORT=$(free_port)
export VSLOP_TOKEN=rec-linux-$$
CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT env"
LOG=$W/vslop.log
# The guest: DAC colour 7 set to white, then line N of the 25 rows
# written every 0.2 s for 7 s.
DRAW='printf "\\007" | dd of=/dev/port bs=1 seek=968 2>/dev/null; for c in 1 2 3; do printf "\\077" | dd of=/dev/port bs=1 seek=969 2>/dev/null; done; i=0; while [ $i -lt 35 ]; do printf "L\\007I\\007N\\007E\\007-\\007$((i/10))\\007$((i%10))\\007" | dd of=/dev/mem bs=1 seek=$((0xB8000+160*(i%25))) conv=notrunc 2>/dev/null; sleep 0.2; i=$((i+1)); done'
KEYS="echo rec-go; $DRAW; echo rec-end-\$((6*7))\r"

build/vslop -kernel "$K" -initrd "$I" -m 256 -timeout 90 -settle 2500 -capture-dir $W/caps \
    -control 127.0.0.1:$PORT,token=$VSLOP_TOKEN \
    -failon 'Kernel panic|BUG:' -keys "$KEYS" -expect 'rec-end-42' </dev/null >"$LOG" 2>&1 &
PID=$!
n=0
until grep -q '^rec-go' "$LOG" 2>/dev/null; do
    kill -0 $PID 2>/dev/null || { cat "$LOG"; echo "FAIL: vslop ended before the guest was ready"; exit 1; }
    n=$((n + 1)); [ $n -lt 600 ] || { kill $PID; echo "FAIL: the guest did not start (log: $LOG)"; exit 1; }
    sleep 0.1
done
S1=$($CTL record start guest fps=10) || { kill $PID; echo "$S1"; echo "FAIL: record start"; exit 1; }
sleep 2
S2=$($CTL record status)
S3=$($CTL record start other 2>&1 || true)
ST=$($CTL stat)
sleep 3
S4=$($CTL record stop) || { kill $PID; echo "$S4"; echo "FAIL: record stop"; exit 1; }
SHOT=$($CTL screenshot) || { kill $PID; echo "$SHOT"; echo "FAIL: screenshot"; exit 1; }
AGAIN=$($CTL record start guest 2>&1 || true)
rc=0; wait $PID || rc=$?
printf '%s\n' "start: $S1" "status: $S2" "second: $S3" "stop: $S4" "screenshot: $SHOT" "again: $AGAIN" "$ST" >$W/ctl.log
[ $rc = 0 ] || { tail -20 "$LOG"; cat $W/ctl.log; echo "FAIL: the guest run (log: $LOG)"; exit 1; }
echo "$S2" | grep -q 'recording .*guest.avi' || { cat $W/ctl.log; echo "FAIL: record status while recording"; exit 1; }
echo "$S3" | grep -q 'already recording' || { cat $W/ctl.log; echo "FAIL: a second start was not refused"; exit 1; }
echo "$ST" | grep -q '^record: recording' || { cat $W/ctl.log; echo "FAIL: stat has no record line"; exit 1; }
echo "$AGAIN" | grep -q 'already exists' || { cat $W/ctl.log; echo "FAIL: an existing file was not refused"; exit 1; }
R=$(python3 tests/avi_check.py $W/caps/guest.avi --frames 46:56 --fps 10 --size 720x400 --min-pictures 15) ||
    { echo "$R"; cat $W/ctl.log; echo "FAIL: the recording (log: $LOG)"; exit 1; }
PNG=$(ls $W/caps/vslop-*.png)
for f in $W/caps/guest.avi $PNG; do
    m=$(stat -c %a "$f"); [ "$m" = 600 ] || { echo "FAIL: $f has mode $m, not 600"; exit 1; }
done
FP=""
if command -v ffprobe >/dev/null; then
    ffmpeg -v error -xerror -i $W/caps/guest.avi -f null - 2>$W/ffmpeg.log || { cat $W/ffmpeg.log; echo "FAIL: ffmpeg cannot decode the recording"; exit 1; }
    FP="; ffmpeg decodes every frame"
fi
echo "PASS: recording a Linux guest over the control port: $R$FP; status/stat lines, second start and overwrite refused, files 0600"

# -record at start; the guest powers off while it records
LOG2=$W/vslop2.log
build/vslop -kernel "$K" -initrd "$I" -m 256 -timeout 90 -settle 2500 -record "$W/boot.avi,fps=5" \
    -failon 'Kernel panic|BUG:' -keys "$DRAW; poweroff -f\r" </dev/null >"$LOG2" 2>&1 ||
    { tail -20 "$LOG2"; echo "FAIL: the -record run (log: $LOG2)"; exit 1; }
R2=$(python3 tests/avi_check.py $W/boot.avi --fps 5 --min-pictures 10) || { echo "$R2"; tail "$LOG2"; echo "FAIL: -record's file"; exit 1; }
grep -q 'recording ended: .*boot.avi' "$LOG2" || { tail "$LOG2"; echo "FAIL: no stop line at exit"; exit 1; }
echo "PASS: -record from the start, finished when the guest powered off: $R2"
