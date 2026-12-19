#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/host/host_record.* src/host/rec_avi.c src/host/jpeg_enc.* src/host/rec_mf_win.c src/core/capture.* src/host/host_audio.c
# The screen recorder (src/host/host_record.c) without a hypervisor, real
# threads and clock: tests/test_record.c's unit run (a stub encoder: the
# tick timeline, the bounded queue and its drop count, size changes,
# sound on the clock, a full drive, free space, parts, finishing on stop
# and at exit, names, the control port's screenshot), plain and under
# TSan; then the real AVI encoder (MJPEG + PCM) writes a 3 s file with a
# tone, checked by tests/avi_check.py (an independent RIFF reader: index,
# counts, JPEGs, sound length = picture length, the tone's place) and by
# ffprobe/ffmpeg when installed (frame count, duration, every frame
# decodes). RECORD_WINE=1: the same built with MinGW and run under Wine,
# where Media Foundation's MP4 path is tried and, if Wine cannot do it,
# the AVI fallback must take over.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/record-test
rm -rf $B; mkdir -p $B/unit $B/tsan $B/avi
REC="src/host/host_record.c src/host/rec_avi.c src/host/jpeg_enc.c src/host/host_audio.c"
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc"
cc $CF -o $B/test_record tests/test_record.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX $REC -lm
$B/test_record unit $B/unit >$B/unit.log 2>&1 || { cat $B/unit.log; echo "FAIL: recorder unit test"; exit 1; }
grep '^PASS' $B/unit.log

# TSan (docs/CODING.md 3.4): the grabber, the writer, the sound thread and the caller
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/tsan-probe - 2>/dev/null && setarch -R $B/tsan-probe 2>/dev/null; then
    cc $CF -fsanitize=thread -o $B/test_record_tsan tests/test_record.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX $REC -lm
    TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" setarch -R $B/test_record_tsan unit $B/tsan >$B/tsan.log 2>&1 ||
        { grep -A30 'WARNING: ThreadSanitizer' $B/tsan.log | head -60; tail -5 $B/tsan.log; echo "FAIL: recorder under TSan"; exit 1; }
    echo "PASS: recorder unit test under TSan: no data races"
else
    echo "SKIP: TSan run (no -fsanitize=thread here)"
fi

# The real AVI encoder
$B/test_record avi $B/avi 3 >$B/avi.log 2>&1 || { cat $B/avi.log; echo "FAIL: recording an AVI"; exit 1; }
R=$(python3 tests/avi_check.py $B/avi/rec.avi --frames 28:33 --fps 10 --size 320x200 --min-pictures 10 --audio \
    --tone 1000:0.5:1.0 --wav $B/avi/rec.wav) || { echo "$R"; cat $B/avi.log; echo "FAIL: the AVI file"; exit 1; }
echo "PASS: AVI (MJPEG + PCM): $R"
if command -v ffprobe >/dev/null; then
    P=$(ffprobe -v error -count_frames -show_entries stream=codec_name,width,height,nb_read_frames,duration \
        -of compact=nk=1 $B/avi/rec.avi) || { echo "FAIL: ffprobe cannot read the AVI"; exit 1; }
    echo "$P" | grep -q 'mjpeg|320|200|3\.[01]' && echo "$P" | grep -q 'pcm_s16le' ||
        { echo "$P"; echo "FAIL: ffprobe's view of the AVI"; exit 1; }
    ffmpeg -v error -xerror -i $B/avi/rec.avi -f null - 2>$B/ffmpeg.log || { cat $B/ffmpeg.log; echo "FAIL: ffmpeg cannot decode every frame"; exit 1; }
    echo "PASS: ffprobe/ffmpeg read and decode it: $(echo $P | tr '\n' ' ')"
else
    echo "SKIP: ffprobe not installed (the AVI was checked by tests/avi_check.py only)"
fi

# The Windows build under Wine: Media Foundation's MP4, or the AVI fallback
if [ -n "$RECORD_WINE" ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null; then
    mkdir -p $B/wine
    x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Werror -Wno-unused-function -Isrc -o $B/test_record.exe \
        tests/test_record.c $MACHINE_SRCS $CTL_SRCS $HOST_WIN $REC src/host/rec_mf_win.c -lws2_32 -liphlpapi -lbcrypt -lole32 -lwinmm -lmfuuid
    WINEDEBUG=-all wine $B/test_record.exe avi 'build\record-test\wine' 2 rec >$B/wine.log 2>&1 || true
    if ls $B/wine/rec.mp4 >/dev/null 2>&1 && grep -q 'recording to .*rec.mp4' $B/wine.log; then
        echo "PASS: Wine: Media Foundation wrote $B/wine/rec.mp4 ($(ffprobe -v error -show_entries format=duration -of csv=p=0 $B/wine/rec.mp4 2>/dev/null) s)"
    elif R=$(python3 tests/avi_check.py $B/wine/rec.avi --audio --fps 10 2>&1); then
        echo "PASS: Wine: Media Foundation refused ($(grep -o 'Media Foundation[^;)]*' $B/wine.log | head -1)); the AVI fallback recorded: $R"
    else
        cat $B/wine.log; echo "$R"; echo "FAIL: the Windows build under Wine recorded nothing usable"; exit 1
    fi
fi
