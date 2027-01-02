#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# virtio-rng (-rng, on by default: src/dev/dev_virtio_rng.c) with a real
# guest on KVM: Alpine's kernel loads rng-core and virtio-rng from the ISO;
# /sys/class/misc/hw_random/rng_current must be virtio_rng.0, 4096 bytes
# from /dev/hwrng must come and must not compress (gzip), and 3 MB must take
# about 3 s (the 1 MB/s rate limit, 64 KB burst; between 2 and 6 s here).
# Then with -rng off: no virtio_rng device (rng_current none). Then a
# snapshot saved with -rng off loads with -rng on (part 3). Needs /dev/kvm, a static busybox,
# bsdtar, unsquashfs, python3 and build/test-alpine.iso (tests/test_iso_boot.sh
# downloads it); skips (exit 0) without them.
# covers: src/dev/dev_virtio_rng.c src/dev/dev_virtio.c src/dev/dev_pci.c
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
trap 'RC=$?; [ $RC != 0 ] || rm -rf $W' EXIT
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
# 3. a snapshot without virtio-rng loads with it (formats frozen in 0.4):
# saved by a vslop started with -rng off (no device, as 0.3), loaded into
# a fresh vslop with the default -rng on; the guest goes on. Needs
# build/test-vmlinuz + build/test-initrd.gz (tests/test_linux_boot.sh).
SNAP=""
if [ -s build/test-vmlinuz ] && [ -s build/test-initrd.gz ]; then
    . tests/free_port.sh
    cat >$W/old.py <<'PY'
import re, socket, sys, time
sys.path.insert(0, "tools")
import vslop_ctl
step, sp, cp, tok = sys.argv[1:5]
h, _, p = sp.rpartition(":")
for _ in range(100):
    try:
        s = socket.create_connection((h, int(p)), timeout=1); break
    except OSError:
        time.sleep(0.2)
else:
    raise SystemExit("FAIL: no serial")
buf = ""
def pump(t=0.2):
    global buf
    s.settimeout(t)
    try:
        d = s.recv(65536).decode("latin-1")
        if "\x1b[6n" in d: s.sendall(b"\x1b[24;1R")
        buf += d
    except socket.timeout:
        pass
def send(t):
    for ch in t: s.sendall(ch.encode()); time.sleep(0.003)
def expect(rx, t):
    end = time.time() + t
    while time.time() < end:
        if re.search(rx, buf): return
        pump()
    raise SystemExit("FAIL: no %r in %r" % (rx, buf[-400:]))
ctl = vslop_ctl.Ctl(cp, tok)
def c(line):
    kind, text, data = ctl.cmd(line)
    if kind not in ("OK", "DATA"):
        raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))
    return data.decode() if isinstance(data, bytes) else text
if step == "save":
    end = time.time() + 90
    while "# " not in buf and time.time() < end:
        send("\r"); pump(0.5)
    send("echo before-$((20+1))\r"); expect(r"before-21", 10)
    c("pause"); c("snapshot save old"); print("saved")
else:
    c("pause"); c("snapshot load old"); c("resume")
    send("\recho after-$((6*7))\r"); expect(r"after-42", 30)
    print("loaded;", [l for l in c("stat").splitlines() if l.startswith("virtio-rng")])
PY
    TOK=rngsnap0123456789abcdef
    vs() {   # vs LOG ARGS...: a guest with serial and control ports
        l=$1; shift
        SP=$(free_port); CP=$(free_port)
        build/vslop -kernel build/test-vmlinuz -initrd build/test-initrd.gz -m 256 -append console=ttyS0 "$@" \
            -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK -snapdir $W </dev/null >$l 2>&1 &
        VP=$!
    }
    vs $W/a.log -rng off
    python3 $W/old.py save 127.0.0.1:$SP 127.0.0.1:$CP $TOK >$W/a.out 2>&1 || true
    kill $VP 2>/dev/null; wait $VP 2>/dev/null || true
    vs $W/b.log
    python3 $W/old.py load 127.0.0.1:$SP 127.0.0.1:$CP $TOK >$W/b.out 2>&1 || true
    kill $VP 2>/dev/null; wait $VP 2>/dev/null || true
    if grep -q saved $W/a.out && grep -q "loaded; \['virtio-rng: 0 bytes" $W/b.out; then
        SNAP="; a -rng off snapshot loaded with -rng on, the guest went on"
    else
        cat $W/a.out $W/b.out; tail -n 20 $W/b.log; echo "FAIL: a snapshot without virtio-rng did not load with it"; exit 1
    fi
fi
echo "PASS: virtio-rng guest: rng_current virtio_rng.0, 4096 bytes read (gzip: $GZ bytes), 3 MB in $MS ms (1 MB/s limit); -rng off: no device$SNAP"
