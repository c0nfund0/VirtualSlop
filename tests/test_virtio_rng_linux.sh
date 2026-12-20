#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# virtio-rng (-rng, on by default: src/dev/dev_virtio_rng.c) with a real
# guest on KVM: Alpine's kernel loads rng-core and virtio-rng from the ISO;
# /sys/class/misc/hw_random/rng_current must be virtio_rng.0, 4096 bytes
# from /dev/hwrng must come and must not compress (gzip), and 3 MB must take
# about 3 s (the 1 MB/s rate limit, 64 KB burst; between 2 and 6 s here).
# Then with -rng off: no virtio_rng device (rng_current none). Needs /dev/kvm, a static busybox,
# bsdtar, unsquashfs, python3 and build/test-alpine.iso (tests/test_iso_boot.sh
# downloads it); skips (exit 0) without them.
# covers: src/dev/dev_virtio_rng.c src/dev/dev_virtio.c
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: virtio-rng guest (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: virtio-rng guest (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do
    command -v $c >/dev/null || { echo "SKIP: virtio-rng guest (needs $c)"; exit 0; }
done
[ -s "$ISO" ] || { echo "SKIP: virtio-rng guest (no $ISO)"; exit 0; }
make -s build/vslop
W=build/vrng-linux
rm -rf $W; mkdir -p $W
trap 'rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/m $W/boot/modloop-virt >/dev/null 2>&1 || true
KO=""
for m in rng-core virtio-rng; do
    k=$(find $W/m -name $m.ko | head -1)
    [ -n "$k" ] || { echo "FAIL: $m.ko not in the ISO's modules"; exit 1; }
    KO="$KO $k"
done
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
rm -rf $W/boot/modloop-virt $W/m
KEYS="insmod /lib/rng-core.ko; insmod /lib/virtio-rng.ko; sleep 1; echo avail=\$(cat /sys/class/misc/hw_random/rng_available); \
echo cur=\$(cat /sys/class/misc/hw_random/rng_current); echo got=\$(head -c 4096 /dev/hwrng | wc -c); \
echo gz=\$(head -c 4096 /dev/hwrng | gzip -c | wc -c); \
a=\$(cut -d' ' -f1 /proc/uptime); head -c 3145728 /dev/hwrng | wc -c >/dev/null; b=\$(cut -d' ' -f1 /proc/uptime); echo took=\$a,\$b; \
echo rng-done-\$((6*7)); poweroff -f\r"
run() {   # $1: log, rest: options; twice if the boot fails
    l=$1; shift
    for try in 1 2; do
        build/vslop -m 256 "$@" -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -keys "$KEYS" \
            -timeout 90 -settle 2500 -failon 'Kernel panic|end trace' -expect rng-done-42 </dev/null >$l 2>&1 && return 0
        echo "  boot $try failed"
    done
    tail -n 30 $l; echo "FAIL: virtio-rng guest did not finish ($*)"; exit 1
}
run $W/on
L=$W/on
CUR=$(grep -ao 'cur=[a-z_.0-9][a-z_.0-9]*' $L | head -1 | cut -d= -f2)
GOT=$(grep -ao 'got=[0-9][0-9]*' $L | head -1 | cut -d= -f2)
GZ=$(grep -ao 'gz=[0-9][0-9]*' $L | head -1 | cut -d= -f2)
T=$(grep -ao 'took=[0-9][0-9.]*,[0-9][0-9.]*' $L | head -1 | cut -d= -f2)
MS=$(echo "$T" | awk -F, '{ printf "%d", ($2 - $1) * 1000 }')
if [ "$CUR" = virtio_rng.0 ] && [ "$GOT" = 4096 ] && [ "${GZ:-0}" -ge 4096 ] && [ "${MS:-0}" -ge 2000 ] && [ "${MS:-0}" -le 6000 ]; then :; else
    grep -a 'avail=\|cur=\|got=\|gz=\|took=\|rng' $L | head; cp $L build/vrng-linux.log
    echo "FAIL: virtio-rng guest: rng_current '$CUR', $GOT bytes, gzip $GZ, 3 MB in $MS ms (log in build/vrng-linux.log)"; exit 1
fi
run $W/off -rng off
if grep -aq 'cur=virtio_rng' $W/off || ! grep -aq 'cur=none' $W/off; then
    grep -a 'avail=\|cur=' $W/off | head; echo "FAIL: -rng off: the guest still found a virtio_rng device"; exit 1
fi
echo "PASS: virtio-rng guest: rng_current virtio_rng.0, 4096 bytes read (gzip: $GZ bytes), 3 MB in $MS ms (1 MB/s limit); -rng off: no device"
