#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers-only: bench/b64/* bench/compare64.py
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
# Skips without a usable /dev/kvm. Not in `make test` (vslbench64 is not
# part of `make all`); tools/test_changed.py runs it for bench/b64 changes.
set -e
cd "$(dirname "$0")/.."
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: vslbench64 test (no usable /dev/kvm)"; exit 0; }
make -s build/vslop build/vslbench64-quick.iso build/vslbench-host
T=$(mktemp -d "${TMPDIR:-/tmp}/vslb64.XXXXXX")
SRV=
trap '[ -n "$SRV" ] && kill $SRV 2>/dev/null; rm -rf "$T"' EXIT
PORT=$(python3 -c 'import socket; s=socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
build/vslbench-host -net-server "$PORT" > "$T/server.log" 2>&1 &
SRV=$!
NET="user,redirect=192.0.2.1:5201-$PORT"
ISO=build/vslbench64-quick.iso
fail=0

# check FILE SMP NET: the results block is complete and every test has a
# value; NET: card (every net row a value), none (n/a no supported NIC), host
check() {
    python3 - "$1" "$2" "$3" <<'PY' || return 1
import re, sys
path, smp, net = sys.argv[1], int(sys.argv[2]), sys.argv[3]
want = """int_alu int_muldiv branch fp_sse2 fp_avx2 crc32c mem_read mem_write mem_copy
lat_4k lat_32k lat_256k lat_2m lat_16m lat_64m lat_256m tlb_4k tlb_2m cpuid rdtsc
pf_os rdmsr_apicbase pio_in pio_out80 pmtimer_read mmio_ioapic mmio_hole_rd
mmio_hole_wr hpet_read hlt_wake irq_timer self_ipi ipi_rt_spin ipi_rt_hlt pf int3
cr3_write invlpg net_ping_gw net_udp_rtt net_udp_tx_pps net_udp_tx_mbps
net_udp_rx_mbps net_doorbell""".split()
host = "host" in path
# what may be n/a: no HPET in vslop, AVX2/SSE4.2 on old CPUs, IPIs on one
# CPU, 2 MB pages on a host without huge pages, the other side's tests
may_na = {"hpet_read", "fp_avx2", "crc32c", "tlb_2m"}
if smp < 2: may_na |= {"ipi_rt_spin", "ipi_rt_hlt"}
vm_only = set(want[want.index("rdmsr_apicbase"):want.index("net_ping_gw")])
may_na |= vm_only if host else {"pf_os"}
if net == "host": may_na |= {"net_ping_gw", "net_doorbell"}
lines = [l for l in open(path, errors="replace").read().splitlines() if "VSLBENCH64 v1 " in l]
text = [l[l.index("VSLBENCH64 v1 "):] for l in lines]
if not any(l.startswith("VSLBENCH64 v1 begin") for l in text) or not any(l.startswith("VSLBENCH64 v1 end") for l in text):
    sys.exit("%s: no complete results block" % path)
res = {}
for l in text:
    p = l.split()
    if len(p) >= 6 and p[2] == "result":
        res[p[3]] = p[5:]
bad = []
for n in want + ["smp_alu_%d" % smp, "smp_read_%d" % smp]:
    v = res.get(n)
    if v is None: bad.append(n + ": missing"); continue
    try:
        float(v[0])
    except ValueError:
        if n.startswith("net_") and net == "none" and " ".join(v) == "n/a no supported NIC": continue
        if not (v[0] == "n/a" and n in may_na): bad.append(n + ": " + " ".join(v))
if bad: sys.exit("%s: %s" % (path, "; ".join(bad)))
print("ok: %s, %d results" % (path, len(res)))
PY
}

run() {  # NAME SMP NET [vslop options]: the quick build powers itself off
    name=$1 smp=$2 net=$3; shift 3
    if ! timeout 300 build/vslop "$@" -cdrom $ISO -boot d -m 768 -smp "$smp" -display none \
            -waitfor 'never-shown' -timeout 280 </dev/null >"$T/$name.out" 2>"$T/$name.err"; then
        echo "FAIL: $name: vslop failed"; tail -5 "$T/$name.err"; fail=1; return
    fi
    cat "$T/$name.out" "$T/$name.err" > "$T/$name.log"
    check "$T/$name.log" "$smp" "$net" || { fail=1; tail -20 "$T/$name.log"; }
}

run bios-smp1 1 none
run bios-smp4 4 card -net "$NET"
OVMF=/usr/share/ovmf/OVMF.fd
if [ -f "$OVMF" ] && [ -f build/b64q/BOOTX64.EFI ]; then
    run uefi-smp2 2 card -bios "$OVMF" -net "$NET,model=e1000e"
else
    echo "SKIP: UEFI part (no $OVMF or no BOOTX64.EFI: MinGW-w64 missing)"
fi
build/vslbench-host -t 0.05 -cpus 2 > "$T/host.log"
check "$T/host.log" 2 host || fail=1
python3 bench/compare64.py "$T/host.log" "$T"/*-smp*.log > "$T/compare.txt" || { echo "FAIL: compare64.py"; fail=1; }
grep -q "^int_alu " "$T/compare.txt" || { echo "FAIL: compare64.py printed no table"; fail=1; }
[ $fail = 0 ] && echo "vslbench64: all checks passed"
exit $fail
