#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtio_mem.* src/ctl/ctl_memory.* src/core/guest_mem.* src/vslop_kvm.c src/core/vslop_snap.c
# The memory of a real Linux guest changed while it runs (KVM, Alpine's
# kernel and its virtio_mem driver, 2 CPUs; -m 256, -mem-max 512):
#   - 256 -> 512 MB: the guest's MemTotal follows, 120 MB of files are
#     written into it and the host's memory for vslop grows by that
#   - up and down several times while two loops write and compare files
#     in memory: no wrong byte, no kernel complaint
#   - a machine snapshot with memory added loads, also after the memory was
#     given back; the files and the loops go on
#   - back to 256 MB: MemTotal follows and the host has its memory again
#   - refusals; vm.cfg keeps the size; the next start asks for it by
#     itself; a reset takes the memory away
# The guest's memory never exceeds 512 MB. Needs /dev/kvm, a static busybox,
# bsdtar, unsquashfs, python3 and build/test-alpine.iso
# (tests/test_iso_boot.sh downloads it). Skips without. Module loading
# crashes guests now and then on the nested-KVM development machine
# (docs/QUESTIONS.md 11): each boot is tried 3 times.
# LIVE_MEMORY_DIR: where its files go (about 700 MB; build/ by default).
set -e
cd "$(dirname "$0")/.."
N="live memory on KVM"
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: $N (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: $N (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do command -v $c >/dev/null || { echo "SKIP: $N (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: $N (no $ISO)"; exit 0; }
[ "$(awk '/^MemAvailable:/ { print int($2 / 1024) }' /proc/meminfo)" -ge 1200 ] || { echo "SKIP: $N (less than 1200 MB of memory free)"; exit 0; }
make -s build/vslop
W=${LIVE_MEMORY_DIR:-build}/live-memory-linux
rm -rf "$W"; mkdir -p "$W/snap"
VM=""
trap 'RC=$?; [ -z "$VM" ] || kill $VM 2>/dev/null || true; [ $RC != 0 ] || rm -rf "$W"' EXIT
bsdtar -xf $ISO -C "$W" boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d "$W/m" "$W/boot/modloop-virt" "modules/*/kernel/drivers/virtio/virtio_mem.ko" >/dev/null 2>&1 || true
KO=$(find "$W/m" -name virtio_mem.ko | head -1)
[ -n "$KO" ] || { echo "FAIL: virtio_mem.ko not in the ISO's modules"; exit 1; }
rm -f "$W/boot/modloop-virt"
# what the guest runs (/lib/NAME in its initrd): MemTotal every second as
# "mt MB"; two loops; files in the memory added, read back once some went
cat >"$W/lm2.sh" <<'G'
insmod /lib/virtio_mem.ko
mem() { sed -n 's/^MemTotal: *\([0-9]*\) .*/\1/p' /proc/meminfo; }
(while :; do echo; echo mt $(($(mem) / 1024)); sleep 1; done) &
G
cat >"$W/lm.sh" <<'G'
echo online_movable >/sys/devices/system/memory/auto_online_blocks
mkdir -p /t; mount -t tmpfs -o size=300m none /t
. /lib/lm2.sh
dd if=/dev/urandom of=/t/src bs=1M count=8 2>/dev/null
io() {
    n=0
    while [ ! -e /t/stop ]; do
        f=/t/f$1$((n % 4))
        cat /t/src >$f || echo lm-wrong; cmp /t/src $f || echo lm-wrong
        n=$((n + 1)); sleep 0.3
    done
    echo; echo lm-loops $n
}
io a & A=$!
io b & B=$!
echo; echo lm-ready-42
while [ $(mem) -lt 470000 ]; do sleep 1; done
dd if=/dev/urandom of=/t/big bs=1M count=120 2>/dev/null; md5sum /t/big >/t/sum
echo; echo lm-big-42
while [ $(mem) -gt 440000 ]; do sleep 1; done
sleep 5; echo; md5sum -c /t/sum
while [ ! -e /t/go ]; do sleep 1; [ $(mem) -lt 430000 ] && n=$((n + 1)) || n=0; [ $n -ge 15 ] && touch /t/go; done
echo; md5sum -c /t/sum; rm /t/big; echo lm-free-42
while [ $(mem) -gt 262144 ]; do sleep 1; done
touch /t/stop; wait $A $B
echo; echo lm-err=$(dmesg | grep -ci 'page allocation failure\|bad page\|out of memory\|virtio_mem.*\(error\|broken\)')
echo lm-end-42
G
python3 tests/make_net_initrd.py "$W/initrd.gz" "$BB" "$KO" "$W/lm.sh" "$W/lm2.sh" >/dev/null

. tests/free_port.sh; PORT=$(free_port); TOK=livemem$$
ctl() { python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK "$@" 2>&1 || true; }
log() { tr -d '\r' <"$W/run.log"; }
until_log() {   # PATTERN SECONDS: 0 = seen
    for i in $(seq 1 $2); do log | grep -aq "$1" && return 0; kill -0 $VM 2>/dev/null || return 1; sleep 1; done
    return 1
}
FAILS=0
bad() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }
want() {   # REPLY PREFIX WHAT
    case "$1" in "$2"*) ;; *) bad "$3: $1";; esac
}
now() { ctl memory | sed -n 's/.* now=\([0-9]*\) .*/\1/p'; }
until_now() {   # LOW HIGH SECONDS: the size is between them
    for i in $(seq 1 $3); do n=$(now); [ "${n:-0}" -ge $1 ] && [ "${n:-0}" -le $2 ] && return 0; sleep 1; done
    return 1
}
total() { log | sed -n 's/^mt \([0-9]*\)$/\1/p' | tail -1; }          # the guest's MemTotal, MB
until_total() { for i in $(seq 1 20); do t=$(total); [ "${t:-0}" -ge $1 ] && [ "${t:-0}" -le $2 ] && return 0; sleep 1; done; return 1; }
rss() { awk '/^RssAnon:/ { print int($2 / 1024) }' /proc/$VM/status; }
start() {   # KEYS EXTRA...
    k=$1; shift
    build/vslop -config "$W/vm.cfg" -snapdir "$W/snap" -control 127.0.0.1:$PORT,token=$TOK -timeout 400 -settle 2500 \
        -failon 'Kernel panic|end trace|BUG:' -expect lm-done-42 -keys "$k" "$@" </dev/null >"$W/run.log" 2>&1 &
    VM=$!
}
stop() { kill $VM 2>/dev/null || true; wait $VM 2>/dev/null || true; VM=""; }

KEYS="\r. /lib/lm.sh\r"
ok=0
for try in 1 2 3; do
    rm -f "$W"/snap/*
    printf 'm = 256\nmem-max = 512\nsmp = 2\nkernel = boot/vmlinuz-virt\ninitrd = initrd.gz\ndisk-reserve = 0\n' >"$W/vm.cfg"
    start "$KEYS"
    if ! until_log 'lm-ready-42' 120; then
        stop; echo "  boot $try failed$(log | grep -aq 'end trace' && echo ' (guest kernel crash)')"; continue
    fi
    ok=1; break
done
[ $ok = 1 ] || { log | tail -n 60; echo "FAIL: guest run"; exit 1; }

want "$(ctl memory)" "OK memory start=256 now=256 asked=256 max=512 step=2 driver=running" "the start"
want "$(ctl memory set 200)" "ERR memory set: 256 MB is what the VM starts with" "below -m"
want "$(ctl memory set 1G)" "ERR memory set: the maximum is 512 MB" "above -mem-max"
T0=$(total); R0=$(rss)
want "$(ctl memory set 512)" "OK memory: 512 MB asked for (was 256 MB)" "to 512 MB"
until_now 512 512 30 || bad "the guest did not take 512 MB: $(ctl memory)"
until_total $((T0 + 225)) 512 || bad "MemTotal after growing: $(total) MB (was $T0)"
T1=$(total)
grep -qx 'mem-now = 512' "$W/vm.cfg" || bad "vm.cfg: $(cat "$W/vm.cfg")"
until_log 'lm-big-42' 90 || bad "120 MB of files in the memory added"
R1=$(rss)
[ "$R1" -ge $((R0 + 90)) ] || bad "the host's memory for vslop: $R0 MB, then $R1 MB"
# a snapshot with it; then some goes, and the snapshot brings it back
ctl pause >/dev/null
want "$(ctl snapshot save grown.snap)" "OK" "a snapshot of 512 MB"
want "$(ctl memory)" "OK memory start=256 now=512" "paused"
ctl resume >/dev/null
want "$(ctl memory set 440)" "OK" "to 440 MB"
until_now 256 490 40 || bad "nothing given back with 120 MB of files in it: $(ctl memory)"
S=$(now)
ctl pause >/dev/null
want "$(ctl snapshot load grown.snap)" "OK" "the snapshot loaded"
want "$(ctl memory)" "OK memory start=256 now=512 asked=512" "its size is back"
ctl resume >/dev/null
sleep 3
# up and down under the loops
for s in 420 512 400 512 380; do
    want "$(ctl memory set $s)" "OK" "to $s MB"
    if [ $s = 512 ]; then until_now 512 512 40 || bad "not up to $s: $(ctl memory)"; else until_now 256 $((s + 24)) 40 || bad "not down to $s: $(ctl memory)"; fi
done
until_log 'lm-free-42' 90 || bad "the files were not read back"
{ log | grep -aq '^/t/big: OK' && ! log | grep -aq '^/t/big: FAILED'; } || bad "120 MB of files changed"
want "$(ctl memory set 256)" "OK" "back to 256 MB"
until_now 256 256 60 || bad "not all given back: $(ctl memory)"
until_log 'lm-end-42' 60 || bad "MemTotal after shrinking: $(total) MB"
T2=$(total); R2=$(rss)
[ "$R2" -le $((R0 + 60)) ] || bad "the host has not its memory back: $R0 MB at the start, $R1 MB with the files, $R2 MB now"
log | grep -aq 'lm-wrong\|differ' && bad "the loops found wrong data"
[ "$(log | grep -ac '^lm-loops [1-9]')" = 2 ] || bad "the loops: $(log | grep -a lm-loops)"
log | grep -aq '^lm-err=0$' || bad "the guest's kernel complained: $(log | grep -a '^lm-err')"
L=$(log | sed -n 's/^lm-loops //p' | tr '\n' ' ')
[ $FAILS = 0 ] || { log | grep -av '^mt \|^$' | tail -n 40; cp "$W/run.log" "$W.log"; }
stop

# the next start: vm.cfg's size, by itself; then a reset
sed -i 's/^mem-now = .*/mem-now = 384/' "$W/vm.cfg"
ok=0
for try in 1 2 3; do
    start "\r. /lib/lm2.sh\r"
    if until_now 384 384 90; then ok=1; break; fi
    stop
done
if [ $ok = 1 ]; then
    until_total $((T0 + 105)) 384 || bad "the next start: MemTotal $(total) MB"
    want "$(ctl reset)" "OK" "a reset"
    until_now 256 256 20 || bad "after a reset: $(ctl memory)"
    want "$(ctl memory)" "OK memory start=256 now=256 asked=384 max=512 step=2 driver=none fixed: " "and before a driver"
    [ "$(rss)" -le 330 ] || bad "a reset left $(rss) MB"
else bad "the next start did not get 384 MB"; fi
stop
[ $FAILS = 0 ] || exit 1
echo "PASS: $N: MemTotal $T0 -> $T1 -> $T2 MB, vslop's memory on the host $R0 -> $R1 -> $R2 MB; up and down under $L write+compare loops, 120 MB of files intact, a snapshot at 512 MB loaded at $S MB; vm.cfg's size at the next start, gone after a reset"
