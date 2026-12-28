#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers-only: bench/b64/* bench/compare64.py bench/page64.py tests/test_b64_diskmark.c
# vslbench64 (bench/README.md "vslbench64"): boots the test build of the
# benchmark OS (build/vslbench64-quick.iso: 0.15 s per test, then ACPI
# power off) under build/vslop with the built-in BIOS at -smp 1 and -smp 4,
# and with UEFI (OVMF, when installed and MinGW-w64 built BOOTX64.EFI) at
# -smp 2; runs vslbench-host; checks that every test reported a value (or
# an n/a it may report) and that bench/compare64.py reads every file.
# Network: `vslbench-host -net-server` on a free port, which the guest
# reaches as 192.0.2.1:5201 through `-net user,redirect=`; the -smp 4 run
# has a virtio-net card, the UEFI run an e1000e, the -smp 1 run none (its
# net rows must say "no supported NIC").
# Disks: test disks from `vslbench-host -make-disk`, one per controller:
# AHCI in the -smp 1 run (behind a disk without the marker on port 0),
# NVMe in the -smp 4 run, virtio-blk in the UEFI run (AHCI there too when
# OVMF is missing); a run with only an unmarked virtio-blk disk must say
# "no marked test disk". Disks without the marker, and the marked disks'
# first 64 KB (the marker), must be byte-identical afterwards.
# Without /dev/kvm only the parts that need no VM run: the marker's unit
# test (tests/test_b64_diskmark.c) and vslbench-host's -make-disk and
# -disk-bench. Not in `make test` (vslbench64 is not part of `make all`);
# tools/test_changed.py runs it for bench/b64 changes.
set -e
cd "$(dirname "$0")/.."
make -s build/vslbench-host
T=$(mktemp -d "${TMPDIR:-/tmp}/vslb64.XXXXXX")
SRV=
trap '[ -n "$SRV" ] && kill $SRV 2>/dev/null; rm -rf "$T"' EXIT
fail=0

# ---- the marker (diskmark.h) and vslbench-host's disk commands
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o "$T/probe" - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror $SAN -o "$T/diskmark" tests/test_b64_diskmark.c
"$T/diskmark" || fail=1
H=build/vslbench-host
sum() { sha256sum "$1" | cut -d' ' -f1; }
$H -make-disk "$T/h.img" 32M > "$T/mk.log" || { echo "FAIL: -make-disk"; fail=1; }
[ "$(head -c 16 "$T/h.img")" = "VSLBENCH64-DISK1" ] && [ "$(stat -c %s "$T/h.img")" = 33554432 ] ||
    { echo "FAIL: -make-disk: no marker or wrong size"; fail=1; }
before=$(sum "$T/h.img")
if $H -make-disk "$T/h.img" 64M > /dev/null 2>&1; then echo "FAIL: -make-disk overwrote a file"; fail=1; fi
[ "$(sum "$T/h.img")" = "$before" ] || { echo "FAIL: -make-disk changed an existing file"; fail=1; }
for bad in 8M 5T 1.5G x ""; do
    if $H -make-disk "$T/bad.img" "$bad" > /dev/null 2>&1 || [ -e "$T/bad.img" ]; then echo "FAIL: -make-disk took size '$bad'"; fail=1; fi
done
$H -make-disk "$T/h.vdi" 64M > /dev/null && $H -make-disk "$T/h.vmdk" 64M > /dev/null ||
    { echo "FAIL: -make-disk .vdi / .vmdk"; fail=1; }
if command -v qemu-img > /dev/null; then
    qemu-img check "$T/h.vdi" > /dev/null 2>&1 || { echo "FAIL: qemu-img check of the .vdi"; fail=1; }
    for f in h.vdi h.vmdk; do
        qemu-img convert -O raw "$T/$f" "$T/conv.raw" && [ "$(head -c 16 "$T/conv.raw")" = "VSLBENCH64-DISK1" ] &&
            [ "$(stat -c %s "$T/conv.raw")" = 67108864 ] || { echo "FAIL: $f read by qemu-img: no marker or wrong size"; fail=1; }
        rm -f "$T/conv.raw"
    done
fi
[ "$(head -c 16 "$T/h-flat.vmdk")" = "VSLBENCH64-DISK1" ] || { echo "FAIL: -make-disk .vmdk: no -flat.vmdk with the marker"; fail=1; }
# -disk-bench: on the test disk; refused on anything else, which stays unchanged
head -c 32M /dev/urandom > "$T/plain.img"
plain=$(sum "$T/plain.img") vdi=$(sum "$T/h.vdi")
$H -disk-bench "$T/h.img" -cache host -t 0.05 > "$T/hd.log" 2> "$T/hd.err" || { echo "FAIL: -disk-bench"; fail=1; }
if $H -disk-bench "$T/plain.img" -t 0.05 > "$T/hp.log" 2> "$T/hp.err"; then echo "FAIL: -disk-bench exit status 0 on a refused file"; fail=1; fi
$H -disk-bench "$T/h.vdi" -t 0.05 > "$T/hv.log" 2> "$T/hv.err" || :
[ "$(sum "$T/plain.img")" = "$plain" ] && [ "$(sum "$T/h.vdi")" = "$vdi" ] ||
    { echo "FAIL: -disk-bench wrote to a file without the marker"; fail=1; }
grep -q "disk_ctrl none (no vslbench64 test disk marker)" "$T/hp.log" &&
    grep -q "disk_seq_wr MB/s n/a no vslbench64 test disk marker" "$T/hp.log" ||
    { echo "FAIL: -disk-bench did not refuse a file without the marker"; cat "$T/hp.log"; fail=1; }
grep -q "disk_ctrl none (a VDI image: give a raw test disk (.img))" "$T/hv.log" || { echo "FAIL: -disk-bench took a .vdi"; fail=1; }
$H -disk-bench "$T/h.vmdk" -cache host -t 0.05 > "$T/hk.log" 2>&1 || :
grep -q "disk_ctrl none (too small (a .vmdk descriptor? give its -flat.vmdk))" "$T/hk.log" ||
    { echo "FAIL: -disk-bench took a .vmdk descriptor"; fail=1; }
cmp -s -n 65536 "$T/h.img" "$T/h-flat.vmdk" 2>/dev/null && { echo "FAIL: two test disks with the same marker"; fail=1; }
grep -q "disk_fill 31 MB in" "$T/hd.log" || { echo "FAIL: -disk-bench did not fill the test area"; fail=1; }
$H -disk-bench "$T/h.img" -cache host -t 0.05 > "$T/hd2.log" 2>&1 || { echo "FAIL: -disk-bench (second run)"; fail=1; }
grep -q "disk_fill done by an earlier run" "$T/hd2.log" || { echo "FAIL: -disk-bench filled the test area twice"; fail=1; }
# O_DIRECT, where the file system has it
if $H -disk-bench "$T/h.img" -t 0.05 > "$T/hd3.log" 2>&1 && grep -q "disk_cache none (O_DIRECT)" "$T/hd3.log"; then
    grep -q "disk_rd4k_qd1 us [0-9]" "$T/hd3.log" || { echo "FAIL: -disk-bench -cache none gave no value"; fail=1; }
else
    echo "note: -disk-bench -cache none not available on this file system"
fi

[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: vslbench64 VM runs (no usable /dev/kvm)"; [ $fail = 0 ] && echo "vslbench64: host checks passed"; exit $fail; }
make -s build/vslop build/vslbench64-quick.iso
PORT=$(python3 -c 'import socket; s=socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
build/vslbench-host -net-server "$PORT" > "$T/server.log" 2>&1 &
SRV=$!
NET="user,redirect=192.0.2.1:5201-$PORT"
ISO=build/vslbench64-quick.iso

# check FILE SMP NET DISK: the results block is complete and every test has a
# value; NET: card (every net row a value), none (n/a no supported NIC), host;
# DISK: a controller (every disk row a sane value from that controller),
# none (n/a no marked test disk), host (n/a needs -disk FILE)
check() {
    python3 - "$1" "$2" "$3" "$4" <<'PY' || return 1
import re, sys
path, smp, net, disk = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
want = """int_alu int_muldiv branch fp_sse2 fp_avx2 crc32c mem_read mem_write mem_copy
lat_4k lat_32k lat_256k lat_2m lat_16m lat_64m lat_256m tlb_4k tlb_2m cpuid rdtsc
pf_os rdmsr_apicbase pio_in pio_out80 pmtimer_read mmio_ioapic mmio_hole_rd
mmio_hole_wr hpet_read hlt_wake irq_timer self_ipi ipi_rt_spin ipi_rt_hlt pf int3
cr3_write invlpg net_ping_gw net_udp_rtt net_udp_tx_pps net_udp_tx_mbps
net_udp_rx_mbps net_doorbell disk_rd4k_qd1 disk_rd4k_iops disk_wr4k_flush
disk_seq_rd disk_seq_wr disk_doorbell""".split()
host = "host" in path
# what may be n/a: no HPET in vslop, AVX2/SSE4.2 on old CPUs, IPIs on one
# CPU, 2 MB pages on a host without huge pages, the other side's tests
may_na = {"hpet_read", "fp_avx2", "crc32c", "tlb_2m"}
if smp < 2: may_na |= {"ipi_rt_spin", "ipi_rt_hlt"}
vm_only = set(want[want.index("rdmsr_apicbase"):want.index("net_ping_gw")])
may_na |= vm_only if host else {"pf_os"}
if net == "host": may_na |= {"net_ping_gw", "net_doorbell", "disk_doorbell"}
lines = [l for l in open(path, errors="replace").read().splitlines() if "VSLBENCH64 v1 " in l]
text = [l[l.index("VSLBENCH64 v1 "):] for l in lines]
if not any(l.startswith("VSLBENCH64 v1 begin") for l in text) or not any(l.startswith("VSLBENCH64 v1 end") for l in text):
    sys.exit("%s: no complete results block" % path)
res, env = {}, {}
for l in text:
    p = l.split()
    if len(p) >= 6 and p[2] == "result":
        res[p[3]] = p[5:]
    if len(p) >= 4 and p[2] == "env":
        env[p[3]] = " ".join(p[4:])
bad = []
for n in want + ["smp_alu_%d" % smp, "smp_read_%d" % smp]:
    v = res.get(n)
    if v is None: bad.append(n + ": missing"); continue
    try:
        float(v[0])
    except ValueError:
        if n.startswith("net_") and net == "none" and " ".join(v) == "n/a no supported NIC": continue
        if n.startswith("disk_") and disk == "none" and " ".join(v) == "n/a no marked test disk": continue
        if n.startswith("disk_") and disk == "host" and " ".join(v) == "n/a needs -disk FILE": continue
        if not (v[0] == "n/a" and n in may_na): bad.append(n + ": " + " ".join(v))
if disk not in ("none", "host"):
    try:
        lat, iops = float(res["disk_rd4k_qd1"][0]), float(res["disk_rd4k_iops"][0])
        wr, rd, sw, db = (float(res[k][0]) for k in ("disk_wr4k_flush", "disk_seq_rd", "disk_seq_wr", "disk_doorbell"))
        if not (0.5 < lat < 100000 and abs(iops * lat / 1e6 - 1) < 0.01 and 0.5 < wr < 1000000
                and 1 < rd < 1000000 and 1 < sw < 1000000 and 10 < db < 10000000):
            bad.append("disk values out of range: %s" % [lat, iops, wr, rd, sw, db])
    except (KeyError, ValueError):
        bad.append("disk rows without values")
    if not env.get("disk_ctrl", "").startswith({"virtio": "virtio-blk"}.get(disk, disk) + " "): bad.append("disk_ctrl: %s" % env.get("disk_ctrl"))
    if "disk_fill" not in env: bad.append("no disk_fill")
elif disk == "none" and not env.get("disk_ctrl", "").startswith("none ("): bad.append("disk_ctrl: %s" % env.get("disk_ctrl"))
if bad: sys.exit("%s: %s" % (path, "; ".join(bad)))
print("ok: %s, %d results" % (path, len(res)))
PY
}

run() {  # NAME SMP NET DISK [vslop options]: the quick build powers itself off
    name=$1 smp=$2 net=$3 disk=$4; shift 4
    if ! timeout 300 build/vslop "$@" -cdrom $ISO -boot d -m 768 -smp "$smp" -display none \
            -waitfor 'never-shown' -timeout 280 </dev/null >"$T/$name.out" 2>"$T/$name.err"; then
        echo "FAIL: $name: vslop failed"; tail -5 "$T/$name.err"; fail=1; return
    fi
    cat "$T/$name.out" "$T/$name.err" > "$T/$name.log"
    check "$T/$name.log" "$smp" "$net" "$disk" || { fail=1; tail -20 "$T/$name.log"; }
}

# disks: marked test disks, and one without the marker (random data)
for d in ahci nvme virtio; do $H -make-disk "$T/$d.img" 32M > /dev/null; head -c 65536 "$T/$d.img" > "$T/$d.head"; done
head -c 16M /dev/urandom > "$T/unmarked.img"
um=$(sum "$T/unmarked.img")
unchanged() {  # the unmarked disk and every marked disk's first 64 KB as before
    [ "$(sum "$T/unmarked.img")" = "$um" ] || { echo "FAIL: $1: the disk without the marker was written"; fail=1; }
    for d in ahci nvme virtio; do
        head -c 65536 "$T/$d.img" | cmp -s - "$T/$d.head" || { echo "FAIL: $1: $d test disk: its marker was written"; fail=1; }
    done
}

run bios-smp1 1 none ahci -drive "$T/unmarked.img,bus=ahci" -drive "$T/ahci.img,bus=ahci"
grep -q "disk_skipped 00:[0-9a-f.]* port 0: no vslbench64 test disk marker" "$T/bios-smp1.log" ||
    { echo "FAIL: bios-smp1: the unmarked disk is not in disk_skipped"; fail=1; }
unchanged bios-smp1
run bios-smp4 4 card nvme -net "$NET" -hda "$T/nvme.img" -hd-bus nvme
OVMF=/usr/share/ovmf/OVMF.fd
if [ -f "$OVMF" ] && [ -f build/b64q/BOOTX64.EFI ]; then
    run uefi-smp2 2 card virtio -bios "$OVMF" -net "$NET,model=e1000e" -drive "$T/virtio.img,bus=virtio"
else
    echo "SKIP: UEFI part (no $OVMF or no BOOTX64.EFI: MinGW-w64 missing)"
    run bios-virtio 1 none virtio -drive "$T/virtio.img,bus=virtio"
fi
run bios-refuse 1 none none -drive "$T/unmarked.img,bus=virtio"
grep -q "disk_skipped .*: no vslbench64 test disk marker" "$T/bios-refuse.log" || { echo "FAIL: bios-refuse: no reason given"; fail=1; }
unchanged "the runs"
build/vslbench-host -t 0.05 -cpus 2 > "$T/host.log"
check "$T/host.log" 2 host host || fail=1
python3 bench/compare64.py "$T/host.log" "$T"/*-smp*.log > "$T/compare.txt" || { echo "FAIL: compare64.py"; fail=1; }
grep -q "^int_alu " "$T/compare.txt" || { echo "FAIL: compare64.py printed no table"; fail=1; }
# the disk rows against vslbench-host's: IOPS and MB/s higher is better, us lower
python3 bench/compare64.py "$T/hd.log" "$T/bios-smp4.log" > "$T/cmpdisk.txt" || { echo "FAIL: compare64.py (disk)"; fail=1; }
python3 - "$T/cmpdisk.txt" <<'PY' || fail=1
import sys
rows = {l.split()[0]: l.split() for l in open(sys.argv[1]) if l.startswith("disk_")}
bad = []
for name in ("disk_rd4k_qd1", "disk_rd4k_iops", "disk_seq_rd"):
    r = rows.get(name)
    if not r or len(r) < 5 or not r[4].startswith("x"):
        bad.append("%s: no ratio" % name); continue
    a, b, x = float(r[2]), float(r[3]), float(r[4][1:])
    want = a / b if r[1] == "us" else b / a
    if abs(x - want) > 0.006 and abs(x / want - 1) > 0.05: bad.append("%s: ratio x%.2f, expected x%.2f" % (name, x, want))
if bad: sys.exit("FAIL: compare64.py disk ratios: " + "; ".join(bad))
PY
[ $fail = 0 ] && echo "vslbench64: all checks passed"
exit $fail
