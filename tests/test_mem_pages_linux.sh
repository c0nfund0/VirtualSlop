#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# covers: src/core/mem_pages.c src/core/mem_pages.h tools/memlat/memlat.c
# -mem-pages on KVM with a real Linux guest: -m 2048, the guest runs
# tools/memlat (build/memlat in its initramfs), which touches MEMLAT_MB of
# its RAM; then vslop's `stat` must say how much of guest RAM is in huge
# pages now: with -mem-pages large some (most of what the guest touched on
# a host with free memory), with small (the default) none. Prints both
# memlat tables (indicative only on a nested development VM). Needs /dev/kvm, a static busybox and THP
# "madvise" or "always" on the host; skips (exit 0) without.
#   MEMLAT_MB=512 (default) - the benchmark's largest working set
#   MEMLAT_ARGS="--quick"   - more of memlat's options
set -e
cd "$(dirname "$0")/.."
K=${VSLOP_TEST_KERNEL:-build/test-vmlinuz}
MB=${MEMLAT_MB:-512}
ARGS=${MEMLAT_ARGS:---quick}
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: -mem-pages on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' ||
    { echo "SKIP: -mem-pages on KVM (needs a statically linked busybox)"; exit 0; }
grep -q '\[never\]' /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null &&
    { echo "SKIP: -mem-pages on KVM (THP is never on this host)"; exit 0; }
[ -s "$K" ] || { echo "SKIP: -mem-pages on KVM (no $K: run tests/test_linux_boot.sh once)"; exit 0; }
make -s build/vslop build/memlat
W=build/mem-pages-linux
rm -rf $W; mkdir -p $W
python3 tests/make_initrd.py $W/initrd.gz "$BB" bin/memlat=build/memlat >/dev/null
unset DISPLAY WAYLAND_DISPLAY
. tests/free_port.sh
fails=0

run() {   # run MODE: boot, memlat, stat; $W/MODE.log, $W/MODE.stat
    mode=$1
    PORT=$(free_port); TOK=mp-$$-token
    CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
    timeout 400 build/vslop -m 2048 -mem-pages "$mode" -kernel "$K" -initrd $W/initrd.gz -timeout 390 -settle 1000 \
        -control 127.0.0.1:$PORT,token=$TOK -failon 'Oops|Kernel panic|BUG: unable to handle' \
        -keys "memlat --max $MB $ARGS; echo MEMLAT-\$((6*7)); sleep 15; echo END-\$((1+1)); poweroff -f\r" \
        -expect 'END-2' </dev/null >$W/$mode.log 2>&1 &
    pid=$!
    i=0
    until grep -q 'MEMLAT-42' $W/$mode.log || [ $i -ge 360 ] || ! kill -0 $pid 2>/dev/null; do sleep 1; i=$((i + 1)); done
    $CTL stat >$W/$mode.stat 2>&1 || true
    wait $pid || true
    echo "--- -mem-pages $mode: $(grep '^memory:' $W/$mode.stat || echo 'no stat line')"
    grep -a -A40 '^memlat:' $W/$mode.log | grep -a -B40 -m1 '^sequential read' | tr -d '\r' || true
}

run large
run small
huge=$(sed -n 's/^memory: .*large pages: yes (2 MB, \([0-9]*\) of .*/\1/p' $W/large.stat)
# The kernel gives huge pages only where it finds free 2 MB blocks: on a
# busy host with little free memory (several test suites at once) that can
# be a small part. Pass: some are huge (the advice took effect and stat
# counts them); fewer than half of what the guest touched is a note.
if grep -q 'MEMLAT-42' $W/large.log && [ -n "$huge" ] && [ "$huge" -ge 2 ]; then
    echo "  ok: large: $huge MB of guest RAM in huge pages after the guest touched $MB MB"
    [ "$huge" -ge $((MB / 2)) ] || echo "  note: less than half of it: the host had few free 2 MB blocks ($(grep MemAvailable /proc/meminfo))"
else echo "  FAIL: large: huge pages '${huge:-?}' MB (log $W/large.log, stat $W/large.stat)"; fails=$((fails + 1)); fi
grep -q 'transparent huge pages (2 MB) asked for' $W/large.log && echo "  ok: large: the note at start" ||
    { echo "  FAIL: large: no note at start"; fails=$((fails + 1)); }
if grep -q 'MEMLAT-42' $W/small.log && grep -q '^memory: 2048 MB, large pages: no (-mem-pages small)' $W/small.stat; then
    echo "  ok: small: stat says no"
else echo "  FAIL: small (log $W/small.log, stat $W/small.stat)"; fails=$((fails + 1)); fi
[ $fails = 0 ] || { echo "FAIL: -mem-pages on KVM ($fails)"; exit 1; }
echo "PASS: -mem-pages on KVM (THP-backed guest RAM, stat's count, memlat in the guest)"
